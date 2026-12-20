#include "unitas/assets/asset_bundle.hpp"

#include "unitas/assets/binary_reader.hpp"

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
} // namespace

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
    return Result<AssetBundleHeader>::ok(std::move(header));
}

Result<AssetBundleHeader> AssetBundleHeader::probe_file(const std::string& path_utf8) {
    auto bytes_r = read_file_prefix(path_utf8, 4096u);
    if (!bytes_r) {
        return Result<AssetBundleHeader>::fail(bytes_r.error().code, bytes_r.error().message);
    }
    return probe(bytes_r.value());
}

} // namespace unitas
