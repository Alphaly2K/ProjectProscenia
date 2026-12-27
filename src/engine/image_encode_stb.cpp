#include "proscenia/engine/image_codec.hpp"
#include "bridge/bridge_internal.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <vector>

#if defined(PROSCENIA_HAS_WEBP)
#include <webp/decode.h>
#endif

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wconversion"
#pragma clang diagnostic ignored "-Wsign-conversion"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-but-set-variable"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4244 4267 4996)
#endif

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#include "stb_image.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#include "stb_image_write.h"

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace proscenia {

namespace {

constexpr int kMaxImageDim = 16384;

void append_bytes_cb(void* ctx, void* data, int size) {
    if (!ctx || !data || size <= 0) return;
    auto* out = static_cast<std::vector<uint8_t>*>(ctx);
    const auto* bytes = static_cast<const uint8_t*>(data);
    out->insert(out->end(), bytes, bytes + static_cast<size_t>(size));
}

} // namespace

bool encode_rgba8_png(const uint8_t* rgba, uint32_t w, uint32_t h, bool bottom_up,
                      std::vector<uint8_t>& out_bytes) {
    out_bytes.clear();
    if (!rgba || w == 0u || h == 0u) return false;
    const size_t row_bytes = static_cast<size_t>(w) * 4u;
    std::vector<uint8_t> top_down;
    const uint8_t* src = rgba;
    if (bottom_up) {
        top_down.resize(row_bytes * static_cast<size_t>(h));
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(top_down.data() + static_cast<size_t>(y) * row_bytes,
                        rgba + static_cast<size_t>(h - 1u - y) * row_bytes, row_bytes);
        }
        src = top_down.data();
    }
    const int ok = stbi_write_png_to_func(append_bytes_cb, &out_bytes, static_cast<int>(w),
                                          static_cast<int>(h), 4, src, static_cast<int>(row_bytes));
    return ok != 0 && !out_bytes.empty();
}

bool encode_rgba8_jpg(const uint8_t* rgba, uint32_t w, uint32_t h, bool bottom_up, int32_t quality,
                      std::vector<uint8_t>& out_bytes) {
    out_bytes.clear();
    if (!rgba || w == 0u || h == 0u) return false;
    const size_t row_bytes = static_cast<size_t>(w) * 4u;
    std::vector<uint8_t> top_down;
    const uint8_t* src = rgba;
    if (bottom_up) {
        top_down.resize(row_bytes * static_cast<size_t>(h));
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(top_down.data() + static_cast<size_t>(y) * row_bytes,
                        rgba + static_cast<size_t>(h - 1u - y) * row_bytes, row_bytes);
        }
        src = top_down.data();
    }
    const int q = static_cast<int>(std::clamp<int32_t>(quality, 1, 100));
    const int ok = stbi_write_jpg_to_func(append_bytes_cb, &out_bytes, static_cast<int>(w),
                                          static_cast<int>(h), 4, src, q);
    return ok != 0 && !out_bytes.empty();
}

bool decode_image_rgba8(const uint8_t* raw_data, size_t raw_len, uint32_t& out_w, uint32_t& out_h,
                        std::vector<uint8_t>& out_rgba) {
    out_w = 0u;
    out_h = 0u;
    out_rgba.clear();
    if (!raw_data || raw_len == 0u || raw_len > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return false;
    }
#if defined(PROSCENIA_HAS_WEBP)
    // Decode RIFF/WEBP via libwebp (BSD-3-Clause) cross-platform, avoiding stb's lack of WebP
    // support and Apple ImageIO's VP8L lossless WebP memory leak on macOS.
    if (raw_len >= 12u && std::memcmp(raw_data, "RIFF", 4) == 0 &&
        std::memcmp(raw_data + 8, "WEBP", 4) == 0) {
        int ww = 0;
        int wh = 0;
        if (WebPGetInfo(raw_data, raw_len, &ww, &wh) && ww > 0 && wh > 0 &&
            ww <= kMaxImageDim && wh <= kMaxImageDim) {
            const size_t total = static_cast<size_t>(ww) * static_cast<size_t>(wh) * 4u;
            out_rgba.resize(total);
            if (WebPDecodeRGBAInto(raw_data, raw_len, out_rgba.data(), total, ww * 4)) {
                out_w = static_cast<uint32_t>(ww);
                out_h = static_cast<uint32_t>(wh);
                return true;
            }
            out_rgba.clear();
        }
        return false;
    }
#endif
    int w = 0;
    int h = 0;
    int comp = 0;
    stbi_uc* pixels = stbi_load_from_memory(raw_data, static_cast<int>(raw_len), &w, &h, &comp, 4);
    if (!pixels) return false;
    if (w <= 0 || h <= 0 || w > kMaxImageDim || h > kMaxImageDim) {
        stbi_image_free(pixels);
        return false;
    }
    const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
    out_rgba.assign(pixels, pixels + total);
    stbi_image_free(pixels);
    out_w = static_cast<uint32_t>(w);
    out_h = static_cast<uint32_t>(h);
    return true;
}

int decode_image_rgba8_strided(const uint8_t* raw_data, size_t raw_len, uint8_t* out_buf,
                               int32_t out_len, int32_t stride, int32_t* out_w, int32_t* out_h) {
    if (!raw_data || raw_len == 0u || raw_len > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return 0;
    }
#if defined(PROSCENIA_HAS_WEBP)
    // Probe and decode RIFF/WEBP directly via libwebp (zero intermediate RGBA copy).
    if (raw_len >= 12u && std::memcmp(raw_data, "RIFF", 4) == 0 &&
        std::memcmp(raw_data + 8, "WEBP", 4) == 0) {
        int ww = 0;
        int wh = 0;
        if (!WebPGetInfo(raw_data, raw_len, &ww, &wh) || ww <= 0 || wh <= 0 ||
            ww > kMaxImageDim || wh > kMaxImageDim) {
            return 0;
        }
        if (out_w) *out_w = static_cast<int32_t>(ww);
        if (out_h) *out_h = static_cast<int32_t>(wh);
        if (!out_buf) return 1;
        const int64_t row_bytes = static_cast<int64_t>(ww) * 4;
        const int64_t abs_stride = stride >= 0 ? stride : -static_cast<int64_t>(stride);
        if (abs_stride < row_bytes || out_len <= 0 ||
            abs_stride > std::numeric_limits<int>::max()) {
            return 0;
        }
        const int64_t min_span = static_cast<int64_t>(wh - 1) * abs_stride + row_bytes;
        if (static_cast<int64_t>(out_len) < min_span) return 0;
        if (stride > 0) {
            return WebPDecodeRGBAInto(raw_data, raw_len, out_buf, static_cast<size_t>(out_len),
                                      stride) != nullptr
                       ? 1
                       : 0;
        }
        // Negative stride (bottom-up destination where out_buf points to row 0 at the high end):
        // decode flipped into the contiguous region starting at the lowest row address.
        WebPDecoderConfig cfg;
        if (!WebPInitDecoderConfig(&cfg)) return 0;
        cfg.options.flip = 1;
        cfg.output.colorspace = MODE_RGBA;
        cfg.output.is_external_memory = 1;
        cfg.output.u.RGBA.rgba = out_buf + static_cast<int64_t>(wh - 1) * stride;
        cfg.output.u.RGBA.stride = static_cast<int>(abs_stride);
        cfg.output.u.RGBA.size = static_cast<size_t>(out_len);
        const VP8StatusCode st = WebPDecode(raw_data, raw_len, &cfg);
        WebPFreeDecBuffer(&cfg.output);
        return (st == VP8_STATUS_OK) ? 1 : 0;
    }
#endif
    if (!out_buf) {
        int w = 0;
        int h = 0;
        int comp = 0;
        if (!stbi_info_from_memory(raw_data, static_cast<int>(raw_len), &w, &h, &comp) || w <= 0 ||
            h <= 0 || w > kMaxImageDim || h > kMaxImageDim) {
            return 0;
        }
        if (out_w) *out_w = static_cast<int32_t>(w);
        if (out_h) *out_h = static_cast<int32_t>(h);
        return 1;
    }
    uint32_t w = 0u;
    uint32_t h = 0u;
    std::vector<uint8_t> rgba;
    if (!decode_image_rgba8(raw_data, raw_len, w, h, rgba)) return 0;
    const int64_t row_bytes = static_cast<int64_t>(w) * 4;
    const int64_t abs_stride = stride >= 0 ? stride : -static_cast<int64_t>(stride);
    if (abs_stride < row_bytes || out_len <= 0 ||
        static_cast<int64_t>(out_len) < static_cast<int64_t>(h - 1u) * abs_stride + row_bytes) {
        return 0;
    }
    if (out_w) *out_w = static_cast<int32_t>(w);
    if (out_h) *out_h = static_cast<int32_t>(h);
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* dst = out_buf + static_cast<int64_t>(y) * stride;
        std::memcpy(dst, rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(row_bytes),
                    static_cast<size_t>(row_bytes));
    }
    return 1;
}

bool save_rgba8_png_file(const std::string& path, uint32_t w, uint32_t h,
                         const std::vector<uint8_t>& rgba) {
    if (path.empty() || w == 0u || h == 0u ||
        rgba.size() < static_cast<size_t>(w) * static_cast<size_t>(h) * 4u) {
        return false;
    }
    std::vector<uint8_t> png;
    if (!encode_rgba8_png(rgba.data(), w, h, /*bottom_up=*/false, png)) {
        return false;
    }
    const std::filesystem::path p(path);
    if (p.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(p.parent_path(), ec);
    }
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    return static_cast<bool>(ofs);
}

namespace bridge_detail {

bool encode_rgba8_png(const uint8_t* rgba, uint32_t w, uint32_t h, bool bottom_up,
                      std::vector<uint8_t>& out_bytes) {
    return proscenia::encode_rgba8_png(rgba, w, h, bottom_up, out_bytes);
}

bool encode_rgba8_jpg(const uint8_t* rgba, uint32_t w, uint32_t h, bool bottom_up, int32_t quality,
                      std::vector<uint8_t>& out_bytes) {
    return proscenia::encode_rgba8_jpg(rgba, w, h, bottom_up, quality, out_bytes);
}

bool decode_image_rgba8(const uint8_t* raw_data, size_t raw_len, uint32_t& out_w, uint32_t& out_h,
                        std::vector<uint8_t>& out_rgba) {
    return proscenia::decode_image_rgba8(raw_data, raw_len, out_w, out_h, out_rgba);
}

} // namespace bridge_detail

} // namespace proscenia
