#include "proscenia/assets/lz4_block.hpp"

#include <cstring>

namespace proscenia {

Result<std::vector<uint8_t>> decompress_lz4_block(std::span<const uint8_t> src,
                                                  size_t uncompressed_size) {
    constexpr size_t kMaxOutput = 256u * 1024u * 1024u;
    if (uncompressed_size > kMaxOutput) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                  "LZ4 uncompressed size exceeds limit");
    }

    std::vector<uint8_t> dst(uncompressed_size);
    size_t sp = 0;
    size_t dp = 0;

    while (sp < src.size()) {
        const uint8_t token = src[sp++];
        size_t lit_len = (token >> 4u) & 0x0Fu;
        if (lit_len == 15u) {
            uint8_t ext = 0;
            do {
                if (sp >= src.size()) {
                    return Result<std::vector<uint8_t>>::fail(
                        ErrorCode::FormatError, "Truncated LZ4 literal length");
                }
                ext = src[sp++];
                lit_len += ext;
            } while (ext == 255u);
        }

        if (lit_len > src.size() - sp || lit_len > dst.size() - dp) {
            return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                      "LZ4 literal copy out of bounds");
        }
        if (lit_len > 0) {
            std::memcpy(dst.data() + dp, src.data() + sp, lit_len);
            sp += lit_len;
            dp += lit_len;
        }

        // Last sequence terminates after literals.
        if (sp == src.size()) {
            break;
        }
        if (src.size() - sp < 2u) {
            return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                      "Truncated LZ4 match offset");
        }
        const uint16_t offset = static_cast<uint16_t>(
            src[sp] | (static_cast<uint16_t>(src[sp + 1]) << 8u));
        sp += 2u;
        if (offset == 0 || offset > dp) {
            return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                      "Invalid LZ4 match offset");
        }

        size_t match_len = (token & 0x0Fu) + 4u;
        if ((token & 0x0Fu) == 15u) {
            uint8_t ext = 0;
            do {
                if (sp >= src.size()) {
                    return Result<std::vector<uint8_t>>::fail(
                        ErrorCode::FormatError, "Truncated LZ4 match length");
                }
                ext = src[sp++];
                match_len += ext;
            } while (ext == 255u);
        }

        if (match_len > dst.size() - dp) {
            return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                      "LZ4 match copy out of bounds");
        }
        // Byte-by-byte copy handles overlapping matches (e.g. RLE where offset < match_len).
        for (size_t i = 0; i < match_len; ++i) {
            dst[dp] = dst[dp - offset];
            ++dp;
        }
    }

    if (dp != uncompressed_size) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                  "LZ4 decoded size mismatch");
    }
    return Result<std::vector<uint8_t>>::ok(std::move(dst));
}

} // namespace proscenia
