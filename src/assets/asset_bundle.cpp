#include "proscenia/assets/asset_bundle.hpp"

#include "proscenia/assets/binary_reader.hpp"
#include "proscenia/assets/lz4_block.hpp"
#include "proscenia/assets/lzma_block.hpp"

#include <cstring>
#include <fstream>

namespace proscenia {

namespace {

constexpr uint64_t kMaxBundleBlocksInfo = 64u * 1024u * 1024u;
constexpr uint64_t kMaxBundleExtractBytes = 256u * 1024u * 1024u;

BundleCompressionKind decode_compression_kind(uint32_t flags) noexcept {
    switch (flags & 0x3Fu) {
        case 0: return BundleCompressionKind::None;
        case 1: return BundleCompressionKind::Lzma;
        case 2: return BundleCompressionKind::Lz4;
        case 3: return BundleCompressionKind::Lz4Hc;
        case 4: return BundleCompressionKind::Lzham;
        default: return BundleCompressionKind::Unknown;
    }
}

Result<uint16_t> read_u16_be(BinaryReader& r) {
    auto b = r.read_bytes(2);
    if (!b) {
        return Result<uint16_t>::fail(b.error().code, b.error().message);
    }
    return Result<uint16_t>::ok(
        static_cast<uint16_t>((static_cast<uint16_t>(b.value()[0]) << 8u) | b.value()[1]));
}

Result<void> compute_blocks_layout(const AssetBundleHeader& hdr, uint64_t available_size,
                                   uint64_t& out_info_off, uint64_t& out_data_off) {
    if (hdr.total_size > available_size) {
        return Result<void>::fail(ErrorCode::FormatError, "UnityFS total_size exceeds buffer");
    }
    if (hdr.compressed_blocks_info_size > kMaxBundleBlocksInfo ||
        hdr.uncompressed_blocks_info_size > kMaxBundleBlocksInfo) {
        return Result<void>::fail(ErrorCode::FormatError,
                                  "UnityFS blocksInfo size exceeds safety limit");
    }
    uint64_t cursor = static_cast<uint64_t>(hdr.header_end_offset);
    // Format >= 7 aligns block info start to 16 bytes when inline (or flag 0x200).
    if (hdr.format_version >= 7u || (hdr.flags & 0x200u) != 0u) {
        const uint64_t rem = cursor % 16u;
        if (rem != 0u) cursor += (16u - rem);
    }

    uint64_t info_off = cursor;
    uint64_t data_off = cursor;
    if (hdr.blocks_info_at_end) {
        if (hdr.compressed_blocks_info_size > hdr.total_size) {
            return Result<void>::fail(ErrorCode::FormatError,
                                      "UnityFS trailing blocksInfo out of bounds");
        }
        info_off = hdr.total_size - hdr.compressed_blocks_info_size;
    } else {
        if (hdr.compressed_blocks_info_size > hdr.total_size - cursor) {
            return Result<void>::fail(ErrorCode::FormatError,
                                      "UnityFS inline blocksInfo out of bounds");
        }
        data_off = cursor + hdr.compressed_blocks_info_size;
    }

    if ((hdr.flags & 0x200u) != 0u) {
        const uint64_t rem = data_off % 16u;
        if (rem != 0u) data_off += (16u - rem);
    }
    if (data_off > hdr.total_size) {
        return Result<void>::fail(ErrorCode::FormatError, "UnityFS data_offset out of bounds");
    }
    out_info_off = info_off;
    out_data_off = data_off;
    return Result<void>::ok();
}

Result<AssetBundleDirectory> parse_blocks_info(const AssetBundleHeader& hdr, uint64_t data_off,
                                               std::span<const uint8_t> comp_info) {
    std::vector<uint8_t> info_bytes;
    if (hdr.info_compression == BundleCompressionKind::None) {
        info_bytes.assign(comp_info.begin(), comp_info.end());
    } else if (hdr.info_compression == BundleCompressionKind::Lz4 ||
               hdr.info_compression == BundleCompressionKind::Lz4Hc) {
        auto dec_r = decompress_lz4_block(comp_info, hdr.uncompressed_blocks_info_size);
        if (!dec_r) {
            return Result<AssetBundleDirectory>::fail(dec_r.error().code, dec_r.error().message);
        }
        info_bytes = std::move(dec_r.value());
    } else if (hdr.info_compression == BundleCompressionKind::Lzma) {
        auto dec_r = decompress_lzma_block(comp_info, hdr.uncompressed_blocks_info_size);
        if (!dec_r) {
            return Result<AssetBundleDirectory>::fail(dec_r.error().code, dec_r.error().message);
        }
        info_bytes = std::move(dec_r.value());
    } else {
        return Result<AssetBundleDirectory>::fail(
            ErrorCode::Unsupported, "Unsupported UnityFS blocksInfo compression (LZHAM)");
    }

    BinaryReader r(info_bytes, ByteOrder::Big);
    if (auto s = r.skip(16u); !s) { // uncompressedDataHash
        return Result<AssetBundleDirectory>::fail(s.error().code, s.error().message);
    }
    auto blk_count_r = r.read_u32();
    if (!blk_count_r || blk_count_r.value() > 1000000u) {
        return Result<AssetBundleDirectory>::fail(ErrorCode::FormatError,
                                                  "Invalid UnityFS block count");
    }

    AssetBundleDirectory dir{};
    dir.header = hdr;
    dir.data_offset = data_off;
    dir.blocks.reserve(blk_count_r.value());
    for (uint32_t i = 0; i < blk_count_r.value(); ++i) {
        auto us = r.read_u32();
        auto cs = r.read_u32();
        auto fl = read_u16_be(r);
        if (!us || !cs || !fl) {
            return Result<AssetBundleDirectory>::fail(ErrorCode::FormatError,
                                                      "Truncated UnityFS block entry");
        }
        dir.blocks.push_back(AssetBundleBlockInfo{us.value(), cs.value(), fl.value()});
    }

    auto node_count_r = r.read_u32();
    if (!node_count_r || node_count_r.value() > 1000000u) {
        return Result<AssetBundleDirectory>::fail(ErrorCode::FormatError,
                                                  "Invalid UnityFS node count");
    }
    dir.nodes.reserve(node_count_r.value());
    for (uint32_t i = 0; i < node_count_r.value(); ++i) {
        auto off = r.read_u64();
        auto sz = r.read_u64();
        auto fl = r.read_u32();
        auto path = r.read_cstring(4096u);
        if (!off || !sz || !fl || !path) {
            return Result<AssetBundleDirectory>::fail(ErrorCode::FormatError,
                                                      "Truncated UnityFS node entry");
        }
        dir.nodes.push_back(AssetBundleNodeInfo{off.value(), sz.value(), fl.value(), path.value()});
    }

    return Result<AssetBundleDirectory>::ok(std::move(dir));
}

template <typename ReadBlockFn>
Result<std::vector<uint8_t>> extract_node_range_impl(const AssetBundleDirectory& dir,
                                                     const std::string& node_path, uint64_t offset,
                                                     uint64_t size, uint64_t archive_size,
                                                     ReadBlockFn&& read_block) {
    const AssetBundleNodeInfo* target = nullptr;
    for (const auto& n : dir.nodes) {
        if (n.path == node_path) {
            target = &n;
            break;
        }
    }
    if (!target) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::NotFound,
                                                  "UnityFS node not found: " + node_path);
    }
    if (offset > target->size || size > target->size - offset) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                  "UnityFS node range out of bounds: " + node_path);
    }
    if (size > kMaxBundleExtractBytes) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::IoError,
                                                  "UnityFS extraction exceeds safety limit");
    }

    std::vector<uint8_t> out(static_cast<size_t>(size));
    if (size == 0u) {
        return Result<std::vector<uint8_t>>::ok(std::move(out));
    }

    const uint64_t want_start = target->offset + offset;
    const uint64_t want_end = want_start + size;
    uint64_t comp_cursor = dir.data_offset;
    uint64_t uncomp_cursor = 0;
    uint64_t copied = 0;
    std::vector<uint8_t> comp_buf;

    for (const auto& blk : dir.blocks) {
        const uint64_t blk_end = uncomp_cursor + blk.uncompressed_size;
        if (comp_cursor > archive_size || blk.compressed_size > archive_size - comp_cursor) {
            return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                      "UnityFS block data out of bounds");
        }
        if (blk_end > want_start && uncomp_cursor < want_end) {
            const uint64_t copy_start = uncomp_cursor > want_start ? uncomp_cursor : want_start;
            const uint64_t copy_end = blk_end < want_end ? blk_end : want_end;
            const size_t copy_len = static_cast<size_t>(copy_end - copy_start);
            if (blk.compression() == BundleCompressionKind::None) {
                const uint64_t rel_off = copy_start - uncomp_cursor;
                auto src_r = read_block(comp_cursor + rel_off, static_cast<uint32_t>(copy_len),
                                        comp_buf);
                if (!src_r) {
                    return Result<std::vector<uint8_t>>::fail(src_r.error().code,
                                                              src_r.error().message);
                }
                const auto src = src_r.value();
                if (src.size() < copy_len) {
                    return Result<std::vector<uint8_t>>::fail(
                        ErrorCode::FormatError, "UnityFS uncompressed block too small");
                }
                std::memcpy(out.data() + static_cast<size_t>(copy_start - want_start),
                            src.data(), copy_len);
                copied += static_cast<uint64_t>(copy_len);
            } else {
                auto src_r = read_block(comp_cursor, blk.compressed_size, comp_buf);
                if (!src_r) {
                    return Result<std::vector<uint8_t>>::fail(src_r.error().code,
                                                              src_r.error().message);
                }
                const auto src = src_r.value();
                std::vector<uint8_t> decoded;
                std::span<const uint8_t> blk_span = src;
                if (blk.compression() == BundleCompressionKind::Lz4 ||
                    blk.compression() == BundleCompressionKind::Lz4Hc) {
                    auto dec_r = decompress_lz4_block(src, blk.uncompressed_size);
                    if (!dec_r) {
                        return Result<std::vector<uint8_t>>::fail(dec_r.error().code,
                                                                  dec_r.error().message);
                    }
                    decoded = std::move(dec_r.value());
                    blk_span = decoded;
                } else if (blk.compression() == BundleCompressionKind::Lzma) {
                    auto dec_r = decompress_lzma_block(src, blk.uncompressed_size);
                    if (!dec_r) {
                        return Result<std::vector<uint8_t>>::fail(dec_r.error().code,
                                                                  dec_r.error().message);
                    }
                    decoded = std::move(dec_r.value());
                    blk_span = decoded;
                } else {
                    return Result<std::vector<uint8_t>>::fail(
                        ErrorCode::Unsupported, "Unsupported UnityFS block compression");
                }
                if (blk_span.size() < blk.uncompressed_size) {
                    return Result<std::vector<uint8_t>>::fail(
                        ErrorCode::FormatError, "UnityFS uncompressed block too small");
                }
                std::memcpy(out.data() + static_cast<size_t>(copy_start - want_start),
                            blk_span.data() + static_cast<size_t>(copy_start - uncomp_cursor),
                            copy_len);
                copied += static_cast<uint64_t>(copy_len);
            }
        }
        comp_cursor += blk.compressed_size;
        uncomp_cursor = blk_end;
        if (uncomp_cursor >= want_end) break;
    }

    if (copied != size) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                  "UnityFS truncated node data: " + node_path);
    }
    return Result<std::vector<uint8_t>>::ok(std::move(out));
}

} // namespace

BundleCompressionKind AssetBundleBlockInfo::compression() const noexcept {
    return decode_compression_kind(flags);
}

Result<AssetBundleHeader> AssetBundleHeader::probe(std::span<const uint8_t> bytes) {
    // Public UnityFS container header is big-endian.
    BinaryReader r(bytes, ByteOrder::Big);

    auto sig_r = r.read_cstring(32);
    if (!sig_r) {
        return Result<AssetBundleHeader>::fail(ErrorCode::FormatError,
                                               "Missing UnityFS signature");
    }
    if (sig_r.value() != "UnityFS") {
        return Result<AssetBundleHeader>::fail(
            ErrorCode::FormatError, "Unsupported bundle signature: " + sig_r.value());
    }

    auto fmt_r = r.read_u32();
    auto player_ver_r = r.read_cstring(64);
    auto engine_ver_r = r.read_cstring(64);
    auto total_size_r = r.read_u64();
    auto comp_info_r = r.read_u32();
    auto uncomp_info_r = r.read_u32();
    auto flags_r = r.read_u32();
    if (!fmt_r || !player_ver_r || !engine_ver_r || !total_size_r || !comp_info_r ||
        !uncomp_info_r || !flags_r) {
        return Result<AssetBundleHeader>::fail(ErrorCode::FormatError,
                                               "Truncated UnityFS header");
    }

    auto eng_ver = UnityVersion::parse(engine_ver_r.value());
    if (!eng_ver) {
        return Result<AssetBundleHeader>::fail(eng_ver.error().code, eng_ver.error().message);
    }

    AssetBundleHeader header{};
    header.signature = sig_r.value();
    header.format_version = fmt_r.value();
    header.player_version = player_ver_r.value();
    header.engine_version = eng_ver.value();
    header.total_size = total_size_r.value();
    header.compressed_blocks_info_size = comp_info_r.value();
    header.uncompressed_blocks_info_size = uncomp_info_r.value();
    header.flags = flags_r.value();
    header.info_compression = decode_compression_kind(header.flags);
    header.blocks_info_at_end = (header.flags & 0x80u) != 0;
    header.header_end_offset = r.position();
    return Result<AssetBundleHeader>::ok(std::move(header));
}

Result<AssetBundleHeader> AssetBundleHeader::probe_file(const std::string& path_utf8) {
    auto bytes_r = read_file_prefix(path_utf8, 4096u);
    if (!bytes_r) {
        return Result<AssetBundleHeader>::fail(bytes_r.error().code, bytes_r.error().message);
    }
    return probe(bytes_r.value());
}

Result<AssetBundleDirectory> AssetBundleDirectory::parse(std::span<const uint8_t> bytes) {
    auto hdr_r = AssetBundleHeader::probe(bytes);
    if (!hdr_r) {
        return Result<AssetBundleDirectory>::fail(hdr_r.error().code, hdr_r.error().message);
    }
    const auto& hdr = hdr_r.value();
    uint64_t info_off = 0;
    uint64_t data_off = 0;
    if (auto lay_r = compute_blocks_layout(hdr, bytes.size(), info_off, data_off); !lay_r) {
        return Result<AssetBundleDirectory>::fail(lay_r.error().code, lay_r.error().message);
    }
    const auto comp_info =
        bytes.subspan(static_cast<size_t>(info_off), hdr.compressed_blocks_info_size);
    return parse_blocks_info(hdr, data_off, comp_info);
}

Result<AssetBundleDirectory> AssetBundleDirectory::parse_file(const std::string& path_utf8) {
    auto hdr_r = AssetBundleHeader::probe_file(path_utf8);
    if (!hdr_r) {
        return Result<AssetBundleDirectory>::fail(hdr_r.error().code, hdr_r.error().message);
    }
    const auto& hdr = hdr_r.value();

    std::ifstream ifs(path_utf8, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return Result<AssetBundleDirectory>::fail(ErrorCode::IoError,
                                                  "Failed to open UnityFS file: " + path_utf8);
    }
    const auto end_pos = ifs.tellg();
    if (end_pos < 0) {
        return Result<AssetBundleDirectory>::fail(ErrorCode::IoError,
                                                  "Failed to stat UnityFS file: " + path_utf8);
    }
    const uint64_t file_size = static_cast<uint64_t>(end_pos);
    uint64_t info_off = 0;
    uint64_t data_off = 0;
    if (auto lay_r = compute_blocks_layout(hdr, file_size, info_off, data_off); !lay_r) {
        return Result<AssetBundleDirectory>::fail(lay_r.error().code, lay_r.error().message);
    }

    std::vector<uint8_t> comp_info(hdr.compressed_blocks_info_size);
    ifs.seekg(static_cast<std::streamoff>(info_off), std::ios::beg);
    if (!comp_info.empty()) {
        ifs.read(reinterpret_cast<char*>(comp_info.data()),
                 static_cast<std::streamsize>(comp_info.size()));
        if (!ifs) {
            return Result<AssetBundleDirectory>::fail(
                ErrorCode::IoError, "Failed to read UnityFS blocksInfo: " + path_utf8);
        }
    }
    return parse_blocks_info(hdr, data_off, comp_info);
}

Result<std::vector<uint8_t>> AssetBundleDirectory::extract_node(
    std::span<const uint8_t> bundle_bytes, const std::string& node_path) const {
    for (const auto& n : nodes) {
        if (n.path == node_path) {
            return extract_node_range(bundle_bytes, node_path, 0u, n.size);
        }
    }
    return Result<std::vector<uint8_t>>::fail(ErrorCode::NotFound,
                                              "UnityFS node not found: " + node_path);
}

Result<std::vector<uint8_t>> AssetBundleDirectory::extract_node_range(
    std::span<const uint8_t> bundle_bytes, const std::string& node_path, uint64_t offset,
    uint64_t size) const {
    return extract_node_range_impl(
        *this, node_path, offset, size, bundle_bytes.size(),
        [&](uint64_t pos, uint32_t len, std::vector<uint8_t>&) {
            return Result<std::span<const uint8_t>>::ok(
                bundle_bytes.subspan(static_cast<size_t>(pos), len));
        });
}

Result<std::vector<uint8_t>> AssetBundleDirectory::extract_node_from_file(
    const std::string& path_utf8, const std::string& node_path) const {
    for (const auto& n : nodes) {
        if (n.path == node_path) {
            return extract_node_range_from_file(path_utf8, node_path, 0u, n.size);
        }
    }
    return Result<std::vector<uint8_t>>::fail(ErrorCode::NotFound,
                                              "UnityFS node not found: " + node_path);
}

Result<std::vector<uint8_t>> AssetBundleDirectory::extract_node_range_from_file(
    const std::string& path_utf8, const std::string& node_path, uint64_t offset,
    uint64_t size) const {
    std::ifstream ifs(path_utf8, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::IoError,
                                                  "Failed to open UnityFS file: " + path_utf8);
    }
    const auto end_pos = ifs.tellg();
    if (end_pos < 0) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::IoError,
                                                  "Failed to stat UnityFS file: " + path_utf8);
    }
    const uint64_t file_size = static_cast<uint64_t>(end_pos);
    return extract_node_range_impl(
        *this, node_path, offset, size, file_size,
        [&](uint64_t pos, uint32_t len, std::vector<uint8_t>& scratch)
            -> Result<std::span<const uint8_t>> {
            scratch.resize(len);
            if (len > 0u) {
                ifs.seekg(static_cast<std::streamoff>(pos), std::ios::beg);
                ifs.read(reinterpret_cast<char*>(scratch.data()),
                         static_cast<std::streamsize>(len));
                if (!ifs) {
                    return Result<std::span<const uint8_t>>::fail(
                        ErrorCode::IoError, "Failed reading UnityFS block: " + path_utf8);
                }
            }
            return Result<std::span<const uint8_t>>::ok(scratch);
        });
}

} // namespace proscenia
