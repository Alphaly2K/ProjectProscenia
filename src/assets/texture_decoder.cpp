#include "proscenia/assets/texture_decoder.hpp"
#include "texture_decoder_ext.hpp"

#include <algorithm>
#include <cstddef>

namespace proscenia {

namespace {

uint16_t read_u16_le(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8u));
}

uint32_t read_u32_le(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) | (static_cast<uint32_t>(p[3]) << 24u);
}

void unpack_rgb565(uint16_t c, uint8_t out[3]) noexcept {
    const uint32_t r = (c >> 11u) & 0x1Fu;
    const uint32_t g = (c >> 5u) & 0x3Fu;
    const uint32_t b = c & 0x1Fu;
    out[0] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
    out[1] = static_cast<uint8_t>((g << 2u) | (g >> 4u));
    out[2] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
}

void decode_bc1_block(const uint8_t* block, uint8_t out_rgba[16][4], bool allow_transparent) noexcept {
    const uint16_t c0 = read_u16_le(block);
    const uint16_t c1 = read_u16_le(block + 2);
    uint8_t palette[4][4]{};
    unpack_rgb565(c0, palette[0]);
    palette[0][3] = 255;
    unpack_rgb565(c1, palette[1]);
    palette[1][3] = 255;

    if (!allow_transparent || c0 > c1) {
        for (int ch = 0; ch < 3; ++ch) {
            palette[2][ch] = static_cast<uint8_t>((2u * palette[0][ch] + palette[1][ch]) / 3u);
            palette[3][ch] = static_cast<uint8_t>((palette[0][ch] + 2u * palette[1][ch]) / 3u);
        }
        palette[2][3] = 255;
        palette[3][3] = 255;
    } else {
        for (int ch = 0; ch < 3; ++ch) {
            palette[2][ch] = static_cast<uint8_t>((palette[0][ch] + palette[1][ch]) / 2u);
            palette[3][ch] = 0;
        }
        palette[2][3] = 255;
        palette[3][3] = 0;
    }

    const uint32_t indices = read_u32_le(block + 4);
    for (int i = 0; i < 16; ++i) {
        const uint32_t idx = (indices >> (static_cast<uint32_t>(i) * 2u)) & 0x3u;
        out_rgba[i][0] = palette[idx][0];
        out_rgba[i][1] = palette[idx][1];
        out_rgba[i][2] = palette[idx][2];
        out_rgba[i][3] = palette[idx][3];
    }
}

void decode_bc3_alpha(const uint8_t* block, uint8_t out_alpha[16]) noexcept {
    const uint8_t a0 = block[0];
    const uint8_t a1 = block[1];
    uint8_t table[8]{};
    table[0] = a0;
    table[1] = a1;
    if (a0 > a1) {
        for (int i = 1; i <= 6; ++i) {
            table[i + 1] = static_cast<uint8_t>(((7 - i) * a0 + i * a1) / 7);
        }
    } else {
        for (int i = 1; i <= 4; ++i) {
            table[i + 1] = static_cast<uint8_t>(((5 - i) * a0 + i * a1) / 5);
        }
        table[6] = 0;
        table[7] = 255;
    }

    uint64_t bits = 0;
    for (int i = 0; i < 6; ++i) {
        bits |= static_cast<uint64_t>(block[2 + i]) << (static_cast<uint64_t>(i) * 8u);
    }
    for (int i = 0; i < 16; ++i) {
        const uint32_t idx = static_cast<uint32_t>((bits >> (static_cast<uint64_t>(i) * 3u)) & 0x7u);
        out_alpha[i] = table[idx];
    }
}

} // namespace

size_t expected_texture_mip0_bytes(uint32_t width, uint32_t height,
                                   int32_t unity_texture_format) noexcept {
    const size_t pixels = static_cast<size_t>(width) * static_cast<size_t>(height);
    const size_t blocks_x = (static_cast<size_t>(width) + 3u) / 4u;
    const size_t blocks_y = (static_cast<size_t>(height) + 3u) / 4u;
    switch (unity_texture_format) {
        case 1: return pixels;               // Alpha8
        case 3: return pixels * 3u;          // RGB24
        case 4:                              // RGBA32
        case 5: return pixels * 4u;          // ARGB32
        case 10: return blocks_x * blocks_y * 8u;  // DXT1 / BC1
        case 12: return blocks_x * blocks_y * 16u; // DXT5 / BC3
        case 13: return pixels * 2u;               // RGBA4444
        case 14: return pixels * 4u;               // BGRA32
        case 25: return blocks_x * blocks_y * 16u; // BC7
        default: return 0u;
    }
}

Result<TranscodedCompressedMip0> extract_compressed_mip0_blocks(
    std::span<const uint8_t> src, uint32_t width, uint32_t height, int32_t unity_texture_format) {
    if (width == 0u || height == 0u) {
        return Result<TranscodedCompressedMip0>::fail(ErrorCode::InvalidArgument,
                                                      "Texture dimensions must be non-zero");
    }
    if (unity_texture_format == 28 || unity_texture_format == 29) {
#if defined(PROSCENIA_HAS_CRUNCH)
        uint32_t crn_w = 0u, crn_h = 0u;
        int32_t dxt_fmt = 0;
        std::vector<uint8_t> dxt_bytes;
        if (!detail::transcode_crunch_mip0_ext(src, crn_w, crn_h, dxt_fmt, dxt_bytes)) {
            return Result<TranscodedCompressedMip0>::fail(
                ErrorCode::FormatError,
                "Failed to unpack Crunch texture (format " +
                    std::to_string(unity_texture_format) + ")");
        }
        if ((dxt_fmt != 10 && dxt_fmt != 12) || crn_w != width || crn_h != height) {
            return Result<TranscodedCompressedMip0>::fail(
                ErrorCode::FormatError, "Crunch mip-0 dimensions/format mismatch");
        }
        const size_t expected = expected_texture_mip0_bytes(width, height, dxt_fmt);
        if (expected == 0u || dxt_bytes.size() < expected) {
            return Result<TranscodedCompressedMip0>::fail(
                ErrorCode::FormatError, "Unpacked Crunch buffer smaller than mip-0 size");
        }
        dxt_bytes.resize(expected);
        return Result<TranscodedCompressedMip0>::ok(
            TranscodedCompressedMip0{width, height, dxt_fmt, std::move(dxt_bytes)});
#else
        return Result<TranscodedCompressedMip0>::fail(
            ErrorCode::Unsupported,
            "Crunch decoder not compiled in (format " + std::to_string(unity_texture_format) + ")");
#endif
    }
    if (unity_texture_format != 10 && unity_texture_format != 12 && unity_texture_format != 25) {
        return Result<TranscodedCompressedMip0>::fail(
            ErrorCode::Unsupported,
            "Texture format is not GPU-uploadable BCn: " + std::to_string(unity_texture_format));
    }
    const size_t required = expected_texture_mip0_bytes(width, height, unity_texture_format);
    if (required == 0u || src.size() < required) {
        return Result<TranscodedCompressedMip0>::fail(
            ErrorCode::FormatError, "Compressed texture buffer smaller than mip-0 size");
    }
    TranscodedCompressedMip0 out{};
    out.width = width;
    out.height = height;
    out.unity_format = unity_texture_format;
    out.blocks.assign(src.data(), src.data() + required);
    return Result<TranscodedCompressedMip0>::ok(std::move(out));
}

Result<DecodedImageRgba8> decode_texture_to_rgba8(
    std::span<const uint8_t> src, uint32_t width, uint32_t height, int32_t unity_texture_format) {
    if (width == 0 || height == 0) {
        return Result<DecodedImageRgba8>::fail(ErrorCode::InvalidArgument,
                                               "Texture dimensions must be non-zero");
    }
#if !defined(PROSCENIA_HAS_BCDEC)
    if (unity_texture_format == 25) {
        return Result<DecodedImageRgba8>::fail(
            ErrorCode::Unsupported, "Unsupported Texture2D format id: 25 (BC7 CPU decoder disabled)");
    }
#endif
#if defined(PROSCENIA_HAS_CRUNCH)
    if (unity_texture_format == 28 || unity_texture_format == 29) { // DXT1Crunched / DXT5Crunched
        uint32_t crn_w = 0, crn_h = 0;
        int32_t dxt_fmt = 0;
        std::vector<uint8_t> dxt_bytes;
        if (!detail::transcode_crunch_mip0_ext(src, crn_w, crn_h, dxt_fmt, dxt_bytes)) {
            return Result<DecodedImageRgba8>::fail(
                ErrorCode::FormatError,
                "Failed to unpack Crunch texture (format " +
                    std::to_string(unity_texture_format) + ")");
        }
        return decode_texture_to_rgba8(dxt_bytes, width, height, dxt_fmt);
    }
#endif
    const size_t required = expected_texture_mip0_bytes(width, height, unity_texture_format);
    if (required == 0) {
        return Result<DecodedImageRgba8>::fail(
            ErrorCode::Unsupported,
            "Unsupported Texture2D format id: " + std::to_string(unity_texture_format));
    }
    if (src.size() < required) {
        return Result<DecodedImageRgba8>::fail(ErrorCode::FormatError,
                                               "Texture source buffer smaller than mip 0 size");
    }

    DecodedImageRgba8 img{};
    img.width = width;
    img.height = height;
    img.pixels.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);

    const size_t pixel_count = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (unity_texture_format == 1) { // Alpha8 -> white RGB + alpha
        for (size_t i = 0; i < pixel_count; ++i) {
            img.pixels[i * 4 + 0] = 255;
            img.pixels[i * 4 + 1] = 255;
            img.pixels[i * 4 + 2] = 255;
            img.pixels[i * 4 + 3] = src[i];
        }
        return Result<DecodedImageRgba8>::ok(std::move(img));
    }
    if (unity_texture_format == 3) { // RGB24
        for (size_t i = 0; i < pixel_count; ++i) {
            img.pixels[i * 4 + 0] = src[i * 3 + 0];
            img.pixels[i * 4 + 1] = src[i * 3 + 1];
            img.pixels[i * 4 + 2] = src[i * 3 + 2];
            img.pixels[i * 4 + 3] = 255;
        }
        return Result<DecodedImageRgba8>::ok(std::move(img));
    }
    if (unity_texture_format == 4) { // RGBA32
        std::copy_n(src.data(), pixel_count * 4u, img.pixels.data());
        return Result<DecodedImageRgba8>::ok(std::move(img));
    }
    if (unity_texture_format == 5) { // ARGB32
        for (size_t i = 0; i < pixel_count; ++i) {
            img.pixels[i * 4 + 0] = src[i * 4 + 1];
            img.pixels[i * 4 + 1] = src[i * 4 + 2];
            img.pixels[i * 4 + 2] = src[i * 4 + 3];
            img.pixels[i * 4 + 3] = src[i * 4 + 0];
        }
        return Result<DecodedImageRgba8>::ok(std::move(img));
    }
    if (unity_texture_format == 13) { // RGBA4444 (little-endian R4G4B4A4 nibbles)
        for (size_t i = 0; i < pixel_count; ++i) {
            const uint16_t p = read_u16_le(src.data() + i * 2u);
            const uint32_t r = (p >> 12u) & 0xFu;
            const uint32_t g = (p >> 8u) & 0xFu;
            const uint32_t b = (p >> 4u) & 0xFu;
            const uint32_t a = p & 0xFu;
            img.pixels[i * 4 + 0] = static_cast<uint8_t>((r << 4u) | r);
            img.pixels[i * 4 + 1] = static_cast<uint8_t>((g << 4u) | g);
            img.pixels[i * 4 + 2] = static_cast<uint8_t>((b << 4u) | b);
            img.pixels[i * 4 + 3] = static_cast<uint8_t>((a << 4u) | a);
        }
        return Result<DecodedImageRgba8>::ok(std::move(img));
    }
    if (unity_texture_format == 14) { // BGRA32
        for (size_t i = 0; i < pixel_count; ++i) {
            img.pixels[i * 4 + 0] = src[i * 4 + 2];
            img.pixels[i * 4 + 1] = src[i * 4 + 1];
            img.pixels[i * 4 + 2] = src[i * 4 + 0];
            img.pixels[i * 4 + 3] = src[i * 4 + 3];
        }
        return Result<DecodedImageRgba8>::ok(std::move(img));
    }

    // Block-compressed DXT1 (10) / DXT5 (12) / BC7 (25).
    const uint32_t blocks_x = (width + 3u) / 4u;
    const uint32_t blocks_y = (height + 3u) / 4u;
    const size_t block_stride =
        (unity_texture_format == 12 || unity_texture_format == 25) ? 16u : 8u;
    size_t src_off = 0;
    for (uint32_t by = 0; by < blocks_y; ++by) {
        for (uint32_t bx = 0; bx < blocks_x; ++bx) {
            uint8_t rgba[16][4]{};
            if (unity_texture_format == 12) {
                uint8_t alphas[16]{};
                decode_bc3_alpha(src.data() + src_off, alphas);
                decode_bc1_block(src.data() + src_off + 8u, rgba, false);
                for (int i = 0; i < 16; ++i) {
                    rgba[i][3] = alphas[i];
                }
#if defined(PROSCENIA_HAS_BCDEC)
            } else if (unity_texture_format == 25) {
                detail::decode_bc7_block_ext(src.data() + src_off, rgba);
#endif
            } else {
                decode_bc1_block(src.data() + src_off, rgba, true);
            }
            src_off += block_stride;

            for (uint32_t py = 0; py < 4u; ++py) {
                const uint32_t y = by * 4u + py;
                if (y >= height) continue;
                for (uint32_t px = 0; px < 4u; ++px) {
                    const uint32_t x = bx * 4u + px;
                    if (x >= width) continue;
                    const size_t dst = (static_cast<size_t>(y) * width + x) * 4u;
                    const size_t si = static_cast<size_t>(py * 4u + px);
                    img.pixels[dst + 0] = rgba[si][0];
                    img.pixels[dst + 1] = rgba[si][1];
                    img.pixels[dst + 2] = rgba[si][2];
                    img.pixels[dst + 3] = rgba[si][3];
                }
            }
        }
    }

    return Result<DecodedImageRgba8>::ok(std::move(img));
}

} // namespace proscenia
