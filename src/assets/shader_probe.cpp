#include "proscenia/assets/shader_probe.hpp"

#include "proscenia/assets/lz4_block.hpp"

#include <algorithm>
#include <cstring>
#include <map>

namespace proscenia {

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
                // Pre-2019.3 SerializedShader uses flat 1D vectors (offsets[], compressedLengths[],
                // decompressedLengths[]) of length n rather than nested 2D vectors.
                size_t cur1 = aligned + 4u + static_cast<size_t>(n) * 4u;
                std::vector<uint32_t> flat[3];
                bool flat_ok = true;
                for (int t = 0; t < 3 && flat_ok; ++t) {
                    if (cur1 + 4u > payload.size()) {
                        flat_ok = false;
                        break;
                    }
                    const uint32_t m = s_u32_le(payload, cur1);
                    cur1 += 4u;
                    if (m != n || static_cast<size_t>(m) * 4u > payload.size() - cur1) {
                        flat_ok = false;
                        break;
                    }
                    flat[t].resize(m);
                    for (uint32_t i = 0; i < m; ++i) {
                        flat[t][i] = s_u32_le(payload, cur1);
                        cur1 += 4u;
                    }
                }
                if (flat_ok && cur1 + 4u <= payload.size()) {
                    const uint32_t blob_len = s_u32_le(payload, cur1);
                    const size_t blob_off = cur1 + 4u;
                    const size_t rem = payload.size() - blob_off;
                    if (blob_len > 0u && blob_len <= rem) {
                        bool ranges_ok = true;
                        ShaderBlobTable out{};
                        out.blob_data_offset = blob_off;
                        out.blob_data_size = blob_len;
                        for (uint32_t i = 0; i < n; ++i) {
                            const uint32_t off = flat[0][i];
                            const uint32_t cl = flat[1][i];
                            const uint32_t dl = flat[2][i];
                            if (off > blob_len || cl > blob_len - off || dl == 0u ||
                                dl > 128u * 1024u * 1024u) {
                                ranges_ok = false;
                                break;
                            }
                            out.programs.push_back(
                                ShaderCompressedProgram{plats[i], off, cl, dl});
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
    auto blobs_r = extract_shader_dxbc_blobs(payload, target_platform);
    if (!blobs_r) {
        return Result<ShaderDxbcScan>::fail(blobs_r.error().code, blobs_r.error().message);
    }
    ShaderDxbcScan combined{};
    combined.blobs.reserve(blobs_r.value().size());
    for (auto& b : blobs_r.value()) {
        combined.blobs.push_back(b.info);
    }
    return Result<ShaderDxbcScan>::ok(std::move(combined));
}

Result<std::vector<ExtractedDxbcBlob>> extract_shader_dxbc_blobs(std::span<const uint8_t> payload,
                                                                 uint32_t target_platform) {
    auto tbl_r = find_shader_blob_table(payload);
    if (!tbl_r) {
        return Result<std::vector<ExtractedDxbcBlob>>::fail(tbl_r.error().code,
                                                            tbl_r.error().message);
    }
    const auto& tbl = tbl_r.value();
    const auto blob = payload.subspan(tbl.blob_data_offset, tbl.blob_data_size);

    std::vector<ExtractedDxbcBlob> out;
    bool matched_platform = false;
    for (const auto& prog : tbl.programs) {
        if (prog.platform != target_platform) continue;
        matched_platform = true;
        const auto comp = blob.subspan(prog.offset, prog.compressed_length);
        auto dec_r = decompress_lz4_block(comp, prog.decompressed_length);
        if (!dec_r) {
            return Result<std::vector<ExtractedDxbcBlob>>::fail(dec_r.error().code,
                                                                dec_r.error().message);
        }
        const auto& dec = dec_r.value();
        auto scan = scan_dxbc_containers(dec);
        for (const auto& info : scan.blobs) {
            if (info.offset_in_payload + info.total_size <= dec.size()) {
                ExtractedDxbcBlob entry{};
                entry.info = info;
                entry.bytes.assign(
                    dec.begin() + static_cast<ptrdiff_t>(info.offset_in_payload),
                    dec.begin() + static_cast<ptrdiff_t>(info.offset_in_payload + info.total_size));
                out.push_back(std::move(entry));
            }
        }
    }
    if (!matched_platform) {
        return Result<std::vector<ExtractedDxbcBlob>>::fail(
            ErrorCode::NotFound, "No shader program for target platform");
    }
    return Result<std::vector<ExtractedDxbcBlob>>::ok(std::move(out));
}

namespace {

void rdef_push_u32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}

void rdef_patch_u32(std::vector<uint8_t>& b, size_t off, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        b[off + static_cast<size_t>(i)] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
    }
}

uint32_t rdef_append_cstr(std::vector<uint8_t>& b, const std::string& s) {
    const uint32_t off = static_cast<uint32_t>(b.size());
    for (char c : s) b.push_back(static_cast<uint8_t>(c));
    b.push_back(0u);
    while ((b.size() & 3u) != 0u) b.push_back(0u);
    return off;
}

uint32_t sm_dim_to_reflect_dim(uint32_t sm_dim) noexcept {
    switch (sm_dim) {
        case 1: return 1;  // BUFFER
        case 2: return 2;  // TEXTURE1D
        case 3: return 4;  // TEXTURE2D
        case 4: return 6;  // TEXTURE2DMS
        case 5: return 8;  // TEXTURE3D
        case 6: return 9;  // TEXTURECUBE
        case 7: return 3;  // TEXTURE1DARRAY
        case 8: return 5;  // TEXTURE2DARRAY
        case 9: return 7;  // TEXTURE2DMSARRAY
        case 10: return 10; // TEXTURECUBEARRAY
        default: return 4;
    }
}

} // namespace

std::vector<uint8_t> synthesize_dxbc_rdef(std::span<const uint8_t> dxbc) {
    std::vector<uint8_t> orig(dxbc.begin(), dxbc.end());
    if (dxbc.size() < 36u || !tag_eq(dxbc, 0u, "DXBC")) {
        return orig;
    }
    const uint32_t chunk_cnt = s_u32_le(dxbc, 28u);
    if (chunk_cnt == 0u || chunk_cnt > 64u || 32u + static_cast<size_t>(chunk_cnt) * 4u > dxbc.size()) {
        return orig;
    }

    const uint8_t* shdr = nullptr;
    uint32_t shdr_size = 0;
    DxbcStage stage = DxbcStage::Pixel;
    for (uint32_t i = 0; i < chunk_cnt; ++i) {
        const uint32_t off = s_u32_le(dxbc, 32u + static_cast<size_t>(i) * 4u);
        if (static_cast<size_t>(off) + 8u > dxbc.size()) return orig;
        const uint32_t sz = s_u32_le(dxbc, static_cast<size_t>(off) + 4u);
        if (static_cast<size_t>(off) + 8u + sz > dxbc.size()) return orig;
        if (tag_eq(dxbc, off, "RDEF")) {
            return orig; // Already has RDEF.
        }
        if (tag_eq(dxbc, off, "SHDR") || tag_eq(dxbc, off, "SHEX")) {
            shdr = dxbc.data() + off + 8u;
            shdr_size = sz;
        }
    }
    if (!shdr || shdr_size < 8u) return orig;

    const std::span<const uint8_t> shdr_span(shdr, shdr_size);
    const uint32_t token_count = shdr_size / 4u;
    const uint32_t ver_tok = s_u32_le(shdr_span, 0u);
    const uint32_t major = (ver_tok >> 4u) & 0xFu;
    const uint32_t minor = ver_tok & 0xFu;
    stage = decode_stage(static_cast<uint16_t>((ver_tok >> 16u) & 0xFFFFu));

    std::map<uint32_t, uint32_t> cbuffers;
    struct TexDecl {
        uint32_t dim = 4;
        uint32_t ret_type = 5; // FLOAT
    };
    std::map<uint32_t, TexDecl> textures;
    std::vector<uint32_t> samplers;
    std::map<uint32_t, uint32_t> struct_bufs;

    auto read_tok = [&](uint32_t i) -> uint32_t {
        return s_u32_le(shdr_span, static_cast<size_t>(i) * 4u);
    };
    for (uint32_t i = 2u; i < token_count;) {
        const uint32_t op_tok = read_tok(i);
        const uint32_t opcode = op_tok & 0x7FFu;
        uint32_t len = (op_tok >> 24u) & 0x7Fu;
        if (opcode == 0x35u /* CUSTOMDATA */) {
            if (i + 1u >= token_count) break;
            len = read_tok(i + 1u);
        }
        if (len == 0u || i + len > token_count) break;

        if (opcode == 0x59u /* DCL_CONSTANT_BUFFER */ && len >= 4u) {
            const uint32_t op0 = read_tok(i + 1u);
            const uint32_t ext_skip = (op0 & 0x80000000u) ? 1u : 0u;
            if (i + 3u + ext_skip < token_count) {
                const uint32_t bind = read_tok(i + 2u + ext_skip);
                const uint32_t vec4s = std::max(1u, read_tok(i + 3u + ext_skip));
                cbuffers[bind] = std::max(cbuffers[bind], vec4s);
            }
        } else if (opcode == 0x58u /* DCL_RESOURCE */ && len >= 4u) {
            const uint32_t dim = (op_tok >> 11u) & 0x1Fu;
            const uint32_t op0 = read_tok(i + 1u);
            const uint32_t ext_skip = (op0 & 0x80000000u) ? 1u : 0u;
            if (i + 3u + ext_skip < token_count) {
                const uint32_t bind = read_tok(i + 2u + ext_skip);
                const uint32_t ret = read_tok(i + 3u + ext_skip) & 0xFu;
                textures[bind] = TexDecl{sm_dim_to_reflect_dim(dim), ret ? ret : 5u};
            }
        } else if (opcode == 0x5Au /* DCL_SAMPLER */ && len >= 3u) {
            const uint32_t op0 = read_tok(i + 1u);
            const uint32_t ext_skip = (op0 & 0x80000000u) ? 1u : 0u;
            if (i + 2u + ext_skip < token_count) {
                samplers.push_back(read_tok(i + 2u + ext_skip));
            }
        } else if ((opcode == 0xA1u /* RESOURCE_RAW */ || opcode == 0xA2u /* RESOURCE_STRUCTURED */) &&
                   len >= 3u) {
            const uint32_t op0 = read_tok(i + 1u);
            const uint32_t ext_skip = (op0 & 0x80000000u) ? 1u : 0u;
            if (i + 2u + ext_skip < token_count) {
                struct_bufs[read_tok(i + 2u + ext_skip)] = opcode;
            }
        }
        i += len;
    }

    std::sort(samplers.begin(), samplers.end());
    samplers.erase(std::unique(samplers.begin(), samplers.end()), samplers.end());

    struct ResEntry {
        std::string name;
        uint32_t type;
        uint32_t ret_type;
        uint32_t dim;
        uint32_t bind;
    };
    std::vector<ResEntry> resources;
    for (const auto& [bind, _] : cbuffers) {
        resources.push_back({"cb" + std::to_string(bind), 0u, 0u, 0u, bind});
    }
    for (const auto& [bind, td] : textures) {
        resources.push_back({"tex" + std::to_string(bind), 2u, td.ret_type, td.dim, bind});
    }
    for (uint32_t bind : samplers) {
        // Prefix with "sampler" so HLSLcc Metal output matches declared identifier names.
        resources.push_back({"sampler" + std::to_string(bind), 3u, 0u, 0u, bind});
    }
    for (const auto& [bind, op] : struct_bufs) {
        resources.push_back({"buf" + std::to_string(bind), (op == 0xA1u) ? 7u : 5u, 0u, 1u, bind});
    }

    const bool is_sm51 = (major > 5u) || (major == 5u && minor >= 1u);
    const size_t rdef_hdr_sz = 28u;
    const size_t res_stride = is_sm51 ? 40u : 32u;
    const size_t cb_stride = 24u;
    const size_t var_stride = (major >= 5u) ? 40u : 24u;
    const size_t type_stride = (major >= 5u) ? 36u : 16u;

    std::vector<uint8_t> rdef;
    rdef_push_u32(rdef, static_cast<uint32_t>(cbuffers.size()));
    rdef_push_u32(rdef, 0u);
    rdef_push_u32(rdef, static_cast<uint32_t>(resources.size()));
    rdef_push_u32(rdef, static_cast<uint32_t>(rdef_hdr_sz));
    const uint32_t stage_code = (stage == DxbcStage::Vertex) ? 0xFFFEu : 0xFFFFu;
    rdef_push_u32(rdef, (stage_code << 16u) | (major << 8u) | minor);
    rdef_push_u32(rdef, 0u);
    rdef_push_u32(rdef, 0u);

    const size_t res_table_off = rdef.size();
    rdef.resize(res_table_off + resources.size() * res_stride, 0u);

    const size_t cb_table_off = rdef.size();
    rdef_patch_u32(rdef, 4u, static_cast<uint32_t>(cb_table_off));
    rdef.resize(cb_table_off + cbuffers.size() * cb_stride, 0u);

    std::vector<size_t> cb_var_offs;
    std::vector<size_t> cb_type_offs;
    for (size_t i = 0; i < cbuffers.size(); ++i) {
        cb_var_offs.push_back(rdef.size());
        rdef.resize(rdef.size() + var_stride, 0u);
    }
    for (size_t i = 0; i < cbuffers.size(); ++i) {
        cb_type_offs.push_back(rdef.size());
        rdef.resize(rdef.size() + type_stride, 0u);
    }

    rdef_patch_u32(rdef, 24u, rdef_append_cstr(rdef, "proscenia_rdef"));

    for (size_t i = 0; i < resources.size(); ++i) {
        const uint32_t name_off = rdef_append_cstr(rdef, resources[i].name);
        const size_t base = res_table_off + i * res_stride;
        rdef_patch_u32(rdef, base + 0u, name_off);
        rdef_patch_u32(rdef, base + 4u, resources[i].type);
        rdef_patch_u32(rdef, base + 8u, resources[i].ret_type);
        rdef_patch_u32(rdef, base + 12u, resources[i].dim);
        rdef_patch_u32(rdef, base + 16u, 0xFFFFFFFFu);
        rdef_patch_u32(rdef, base + 20u, resources[i].bind);
        rdef_patch_u32(rdef, base + 24u, 1u);
        rdef_patch_u32(rdef, base + 28u, 0u);
    }

    size_t idx = 0;
    for (const auto& [bind, vec4s] : cbuffers) {
        const uint32_t cb_name_off = rdef_append_cstr(rdef, "cb" + std::to_string(bind));
        const uint32_t var_name_off = rdef_append_cstr(rdef, "cb" + std::to_string(bind) + "_data");
        const uint32_t byte_size = vec4s * 16u;

        const size_t cb_base = cb_table_off + idx * cb_stride;
        rdef_patch_u32(rdef, cb_base + 0u, cb_name_off);
        rdef_patch_u32(rdef, cb_base + 4u, 1u);
        rdef_patch_u32(rdef, cb_base + 8u, static_cast<uint32_t>(cb_var_offs[idx]));
        rdef_patch_u32(rdef, cb_base + 12u, byte_size);
        rdef_patch_u32(rdef, cb_base + 16u, 0u);
        rdef_patch_u32(rdef, cb_base + 20u, 0u);

        const size_t var_base = cb_var_offs[idx];
        rdef_patch_u32(rdef, var_base + 0u, var_name_off);
        rdef_patch_u32(rdef, var_base + 4u, 0u);
        rdef_patch_u32(rdef, var_base + 8u, byte_size);
        rdef_patch_u32(rdef, var_base + 12u, 2u);
        rdef_patch_u32(rdef, var_base + 16u, static_cast<uint32_t>(cb_type_offs[idx]));
        rdef_patch_u32(rdef, var_base + 20u, 0u);

        const size_t t_base = cb_type_offs[idx];
        rdef[t_base + 0u] = 1u; // SVC_VECTOR
        rdef[t_base + 2u] = 3u; // SVT_FLOAT
        rdef[t_base + 4u] = 1u; // Rows
        rdef[t_base + 6u] = 4u; // Columns
        rdef[t_base + 8u] = static_cast<uint8_t>(vec4s & 0xFFu);
        rdef[t_base + 9u] = static_cast<uint8_t>((vec4s >> 8u) & 0xFFu);
        ++idx;
    }

    std::vector<uint8_t> out;
    out.reserve(dxbc.size() + 12u + rdef.size());
    out.insert(out.end(), orig.begin(), orig.begin() + 32);
    rdef_patch_u32(out, 28u, chunk_cnt + 1u);
    for (uint32_t i = 0; i < chunk_cnt; ++i) {
        const uint32_t old_off = s_u32_le(dxbc, 32u + static_cast<size_t>(i) * 4u);
        rdef_push_u32(out, old_off + 4u);
    }
    rdef_push_u32(out, static_cast<uint32_t>(dxbc.size() + 4u));
    out.insert(out.end(), orig.begin() + static_cast<ptrdiff_t>(32u + chunk_cnt * 4u), orig.end());
    out.insert(out.end(), {'R', 'D', 'E', 'F'});
    rdef_push_u32(out, static_cast<uint32_t>(rdef.size()));
    out.insert(out.end(), rdef.begin(), rdef.end());
    rdef_patch_u32(out, 24u, static_cast<uint32_t>(out.size()));
    return out;
}

} // namespace proscenia
