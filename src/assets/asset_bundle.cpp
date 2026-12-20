#include "unitas/assets/asset_bundle.hpp"

#include "unitas/assets/binary_reader.hpp"
#include "unitas/assets/lz4_block.hpp"

#include <cstring>

namespace unitas {

namespace {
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
    if (hdr.total_size > bytes.size()) {
        return Result<AssetBundleDirectory>::fail(ErrorCode::FormatError,
                                                  "UnityFS total_size exceeds buffer");
    }

    size_t cursor = hdr.header_end_offset;
    // Format >= 7 aligns block info start to 16 bytes when inline (or flag 0x200).
    if (hdr.format_version >= 7u || (hdr.flags & 0x200u) != 0u) {
        const size_t rem = cursor % 16u;
        if (rem != 0) cursor += (16u - rem);
    }

    size_t info_off = cursor;
    size_t data_off = cursor;
    if (hdr.blocks_info_at_end) {
        if (hdr.compressed_blocks_info_size > bytes.size()) {
            return Result<AssetBundleDirectory>::fail(ErrorCode::FormatError,
                                                      "UnityFS trailing blocksInfo out of bounds");
        }
        info_off = static_cast<size_t>(hdr.total_size) - hdr.compressed_blocks_info_size;
    } else {
        data_off = cursor + hdr.compressed_blocks_info_size;
        if (data_off > bytes.size()) {
            return Result<AssetBundleDirectory>::fail(ErrorCode::FormatError,
                                                      "UnityFS inline blocksInfo out of bounds");
        }
    }

    if (hdr.flags & 0x200u) {
        const size_t rem = data_off % 16u;
        if (rem != 0) data_off += (16u - rem);
    }

    const auto comp_info = bytes.subspan(info_off, hdr.compressed_blocks_info_size);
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
    } else {
        return Result<AssetBundleDirectory>::fail(
            ErrorCode::Unsupported, "Unsupported UnityFS blocksInfo compression (LZMA/LZHAM)");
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

Result<std::vector<uint8_t>> AssetBundleDirectory::extract_node(
    std::span<const uint8_t> bundle_bytes, const std::string& node_path) const {
    const AssetBundleNodeInfo* target = nullptr;
    for (const auto& n : nodes) {
        if (n.path == node_path) {
            target = &n;
            break;
        }
    }
    if (!target) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::NotFound,
                                                  "UnityFS node not found: " + node_path);
    }

    // Reconstruct only the uncompressed bytes spanning [target->offset, target->offset+size).
    std::vector<uint8_t> out(static_cast<size_t>(target->size));
    const uint64_t want_start = target->offset;
    const uint64_t want_end = target->offset + target->size;
    uint64_t comp_cursor = data_offset;
    uint64_t uncomp_cursor = 0;

    for (const auto& blk : blocks) {
        const uint64_t blk_end = uncomp_cursor + blk.uncompressed_size;
        if (comp_cursor + blk.compressed_size > bundle_bytes.size()) {
            return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                      "UnityFS block data out of bounds");
        }
        if (blk_end > want_start && uncomp_cursor < want_end) {
            const auto src = bundle_bytes.subspan(static_cast<size_t>(comp_cursor),
                                                  blk.compressed_size);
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
            } else if (blk.compression() != BundleCompressionKind::None) {
                return Result<std::vector<uint8_t>>::fail(
                    ErrorCode::Unsupported, "Unsupported UnityFS block compression");
            }
            if (blk_span.size() < blk.uncompressed_size) {
                return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                          "UnityFS uncompressed block too small");
            }
            const uint64_t copy_start = uncomp_cursor > want_start ? uncomp_cursor : want_start;
            const uint64_t copy_end = blk_end < want_end ? blk_end : want_end;
            const size_t copy_len = static_cast<size_t>(copy_end - copy_start);
            std::memcpy(out.data() + static_cast<size_t>(copy_start - want_start),
                        blk_span.data() + static_cast<size_t>(copy_start - uncomp_cursor),
                        copy_len);
        }
        comp_cursor += blk.compressed_size;
        uncomp_cursor = blk_end;
        if (uncomp_cursor >= want_end) break;
    }
    return Result<std::vector<uint8_t>>::ok(std::move(out));
}

} // namespace unitas
