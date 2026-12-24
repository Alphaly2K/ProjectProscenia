#include "gdiplus_shim.hpp"

#if defined(LEANCLR_STATIC)
#include "bcl/mono/managed_layouts.h"
#include "public/leanclr.h"
#include "vm/class.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_set>
#include <vector>

namespace {

constexpr int32_t kGdipOk = 0;
constexpr int32_t kGdipInvalidParameter = 2;
constexpr int32_t kGdipOutOfMemory = 3;

constexpr int32_t kFmt24bppRgb = 0x21808;
constexpr int32_t kFmt32bppRgb = 0x22009;
constexpr int32_t kFmt32bppArgb = 0x26200A;
constexpr int32_t kFmt32bppPArgb = 0xE200B;

struct GdipBitmap {
    int32_t width = 0;
    int32_t height = 0;
    int32_t format = kFmt32bppArgb;
    std::vector<uint8_t> rgba; // width * height * 4 bytes, row-major
};

struct GdipGraphics {
    GdipBitmap* target = nullptr;
};

struct GdipGuid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
};
static_assert(sizeof(GdipGuid) == 16u, "GdipGuid must be 16 bytes");

struct GdipImageCodecInfoLayout {
    GdipGuid clsid;
    GdipGuid format_id;
    const char16_t* codec_name;
    const char16_t* dll_name;
    const char16_t* format_description;
    const char16_t* filename_extension;
    const char16_t* mime_type;
    uint32_t flags;
    uint32_t version;
    uint32_t sig_count;
    uint32_t sig_size;
    const uint8_t* sig_pattern;
    const uint8_t* sig_mask;
};
static_assert(sizeof(void*) != 8u || sizeof(GdipImageCodecInfoLayout) == 104u,
              "GdipImageCodecInfo layout mismatch");

std::unordered_set<GdipBitmap*> g_bitmaps;
std::unordered_set<GdipGraphics*> g_graphics;

void set_status(LeanclrStackObject* ret, int32_t status) {
    if (ret) leanclr_set_return_value(ret, &status, sizeof(status));
}

uint32_t png_crc32(const uint8_t* data, size_t len) {
    static uint32_t table[256] = {};
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256u; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1u)) : (c >> 1u);
            }
            table[i] = c;
        }
        init = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8u);
    }
    return c ^ 0xFFFFFFFFu;
}

uint32_t png_adler32(const uint8_t* data, size_t len) {
    uint32_t a = 1u;
    uint32_t b = 0u;
    for (size_t i = 0; i < len; ++i) {
        a = (a + data[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16u) | a;
}

void append_be32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24u) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16u) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void append_chunk(std::vector<uint8_t>& out, const char tag[4], const uint8_t* data, size_t len) {
    append_be32(out, static_cast<uint32_t>(len));
    const size_t tag_pos = out.size();
    out.insert(out.end(), tag, tag + 4);
    if (len > 0 && data) out.insert(out.end(), data, data + len);
    const uint32_t crc = png_crc32(out.data() + tag_pos, 4u + len);
    append_be32(out, crc);
}

// Encodes RGBA pixels (row-major) into a standards-compliant stored-DEFLATE PNG.
std::vector<uint8_t> encode_png_stored(const uint8_t* rgba, int32_t w, int32_t h) {
    std::vector<uint8_t> out;
    if (!rgba || w <= 0 || h <= 0) return out;
    const size_t row_bytes = static_cast<size_t>(w) * 4u;
    const size_t raw_size = static_cast<size_t>(h) * (1u + row_bytes);
    std::vector<uint8_t> raw(raw_size);
    for (int32_t y = 0; y < h; ++y) {
        const size_t dst_off = static_cast<size_t>(y) * (1u + row_bytes);
        raw[dst_off] = 0u; // Filter type 0 (None)
        std::memcpy(raw.data() + dst_off + 1u, rgba + static_cast<size_t>(y) * row_bytes,
                    row_bytes);
    }

    std::vector<uint8_t> zlib;
    zlib.reserve(raw_size + (raw_size / 65535u + 1u) * 5u + 6u);
    zlib.push_back(0x78u); // CMF: DEFLATE, 32K window
    zlib.push_back(0x01u); // FLG: check bits valid, no dict
    size_t pos = 0;
    while (pos < raw_size) {
        const size_t block = std::min<size_t>(65535u, raw_size - pos);
        const bool is_last = (pos + block == raw_size);
        zlib.push_back(is_last ? 0x01u : 0x00u);
        const uint16_t blen = static_cast<uint16_t>(block);
        const uint16_t nlen = static_cast<uint16_t>(~blen);
        zlib.push_back(static_cast<uint8_t>(blen & 0xFFu));
        zlib.push_back(static_cast<uint8_t>((blen >> 8u) & 0xFFu));
        zlib.push_back(static_cast<uint8_t>(nlen & 0xFFu));
        zlib.push_back(static_cast<uint8_t>((nlen >> 8u) & 0xFFu));
        zlib.insert(zlib.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos),
                    raw.begin() + static_cast<std::ptrdiff_t>(pos + block));
        pos += block;
    }
    append_be32(zlib, png_adler32(raw.data(), raw.size()));

    static const uint8_t kSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    out.reserve(8u + 25u + 12u + zlib.size() + 12u);
    out.insert(out.end(), kSig, kSig + 8);
    std::vector<uint8_t> ihdr;
    ihdr.reserve(13u);
    append_be32(ihdr, static_cast<uint32_t>(w));
    append_be32(ihdr, static_cast<uint32_t>(h));
    ihdr.push_back(8u); // bit depth
    ihdr.push_back(6u); // RGBA
    ihdr.push_back(0u); // compression
    ihdr.push_back(0u); // filter
    ihdr.push_back(0u); // interlace
    append_chunk(out, "IHDR", ihdr.data(), ihdr.size());
    append_chunk(out, "IDAT", zlib.data(), zlib.size());
    append_chunk(out, "IEND", nullptr, 0u);
    return out;
}

void draw_bitmap_bilinear(const GdipBitmap& src, GdipBitmap& dst, float dx, float dy, float dw,
                          float dh) {
    if (src.width <= 0 || src.height <= 0 || dst.width <= 0 || dst.height <= 0 || dw <= 0.0f ||
        dh <= 0.0f) {
        return;
    }
    const int32_t x0 = std::max(0, static_cast<int32_t>(std::floor(dx)));
    const int32_t y0 = std::max(0, static_cast<int32_t>(std::floor(dy)));
    const int32_t x1 = std::min(dst.width, static_cast<int32_t>(std::ceil(dx + dw)));
    const int32_t y1 = std::min(dst.height, static_cast<int32_t>(std::ceil(dy + dh)));
    for (int32_t y = y0; y < y1; ++y) {
        const float v = (static_cast<float>(y) - dy + 0.5f) / dh * static_cast<float>(src.height) -
                        0.5f;
        const float cv = std::clamp(v, 0.0f, static_cast<float>(src.height - 1));
        const int32_t sy0 = static_cast<int32_t>(std::floor(cv));
        const int32_t sy1 = std::min(src.height - 1, sy0 + 1);
        const float fy = cv - static_cast<float>(sy0);
        for (int32_t x = x0; x < x1; ++x) {
            const float u =
                (static_cast<float>(x) - dx + 0.5f) / dw * static_cast<float>(src.width) - 0.5f;
            const float cu = std::clamp(u, 0.0f, static_cast<float>(src.width - 1));
            const int32_t sx0 = static_cast<int32_t>(std::floor(cu));
            const int32_t sx1 = std::min(src.width - 1, sx0 + 1);
            const float fx = cu - static_cast<float>(sx0);
            const uint8_t* p00 =
                src.rgba.data() + (static_cast<size_t>(sy0) * static_cast<size_t>(src.width) +
                                   static_cast<size_t>(sx0)) * 4u;
            const uint8_t* p10 =
                src.rgba.data() + (static_cast<size_t>(sy0) * static_cast<size_t>(src.width) +
                                   static_cast<size_t>(sx1)) * 4u;
            const uint8_t* p01 =
                src.rgba.data() + (static_cast<size_t>(sy1) * static_cast<size_t>(src.width) +
                                   static_cast<size_t>(sx0)) * 4u;
            const uint8_t* p11 =
                src.rgba.data() + (static_cast<size_t>(sy1) * static_cast<size_t>(src.width) +
                                   static_cast<size_t>(sx1)) * 4u;
            uint8_t* out =
                dst.rgba.data() + (static_cast<size_t>(y) * static_cast<size_t>(dst.width) +
                                   static_cast<size_t>(x)) * 4u;
            for (int c = 0; c < 4; ++c) {
                const float top = static_cast<float>(p00[c]) * (1.0f - fx) +
                                  static_cast<float>(p10[c]) * fx;
                const float bot = static_cast<float>(p01[c]) * (1.0f - fx) +
                                  static_cast<float>(p11[c]) * fx;
                out[c] = static_cast<uint8_t>(
                    std::clamp(std::lround(top * (1.0f - fy) + bot * fy), 0L, 255L));
            }
        }
    }
}

void gdip_uname(LeanclrMethodPointer, const LeanclrMethodInfo*, const LeanclrStackObject* args,
                LeanclrStackObject* ret, LeanclrException**) {
    size_t off = 0;
    void* buf = nullptr;
    leanclr_get_argument(args, &off, &buf, sizeof(buf));
    if (buf) {
        std::memset(buf, 0, 65u);
        std::memcpy(buf, "Linux", 6u);
    }
    if (std::getenv("PROSCENIA_DEBUG_GDIP")) std::fprintf(stderr, "[GDIP] uname -> Linux\n");
    set_status(ret, 0);
}

void gdip_startup(LeanclrMethodPointer, const LeanclrMethodInfo*, const LeanclrStackObject* args,
                  LeanclrStackObject* ret, LeanclrException**) {
    size_t off = 0;
    void** token_out = nullptr;
    leanclr_get_argument(args, &off, &token_out, sizeof(token_out));
    if (token_out) *token_out = reinterpret_cast<void*>(static_cast<uintptr_t>(1u));
    if (std::getenv("PROSCENIA_DEBUG_GDIP")) std::fprintf(stderr, "[GDIP] GdiplusStartup\n");
    set_status(ret, kGdipOk);
}

void gdip_shutdown(LeanclrMethodPointer, const LeanclrMethodInfo*, const LeanclrStackObject*,
                   LeanclrStackObject*, LeanclrException**) {}

void gdip_ok_stub(LeanclrMethodPointer, const LeanclrMethodInfo*, const LeanclrStackObject*,
                  LeanclrStackObject* ret, LeanclrException**) {
    set_status(ret, kGdipOk);
}

void gdip_create_bitmap_from_scan0(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                   const LeanclrStackObject* args, LeanclrStackObject* ret,
                                   LeanclrException**) {
    size_t off = 0;
    int32_t width = 0, height = 0, stride = 0, format = 0;
    void* scan0 = nullptr;
    void** out_bmp = nullptr;
    leanclr_get_argument(args, &off, &width, sizeof(width));
    leanclr_get_argument(args, &off, &height, sizeof(height));
    leanclr_get_argument(args, &off, &stride, sizeof(stride));
    leanclr_get_argument(args, &off, &format, sizeof(format));
    leanclr_get_argument(args, &off, &scan0, sizeof(scan0));
    leanclr_get_argument(args, &off, &out_bmp, sizeof(out_bmp));
    if (!out_bmp || width <= 0 || height <= 0) {
        set_status(ret, kGdipInvalidParameter);
        return;
    }
    auto* bmp = new (std::nothrow) GdipBitmap{};
    if (!bmp) {
        set_status(ret, kGdipOutOfMemory);
        return;
    }
    bmp->width = width;
    bmp->height = height;
    bmp->format = format;
    bmp->rgba.assign(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u, 0u);
    if (scan0 && stride != 0) {
        const auto* base = static_cast<const uint8_t*>(scan0);
        const bool is_24 = (format == kFmt24bppRgb);
        const bool is_32 = (format == kFmt32bppArgb || format == kFmt32bppRgb ||
                            format == kFmt32bppPArgb);
        if (is_32 || is_24) {
            for (int32_t y = 0; y < height; ++y) {
                const uint8_t* src_row = base + static_cast<std::ptrdiff_t>(y) * stride;
                uint8_t* dst_row = bmp->rgba.data() +
                                   static_cast<size_t>(y) * static_cast<size_t>(width) * 4u;
                if (is_32) {
                    const bool force_opaque = (format == kFmt32bppRgb);
                    for (int32_t x = 0; x < width; ++x) {
                        const size_t dx = static_cast<size_t>(x) * 4u;
                        // GDI+ 32bpp RGB/ARGB/PARGB layouts are B, G, R, A in little-endian memory.
                        dst_row[dx + 0u] = src_row[dx + 2u];
                        dst_row[dx + 1u] = src_row[dx + 1u];
                        dst_row[dx + 2u] = src_row[dx + 0u];
                        dst_row[dx + 3u] = force_opaque ? 255u : src_row[dx + 3u];
                    }
                } else {
                    for (int32_t x = 0; x < width; ++x) {
                        const size_t dx = static_cast<size_t>(x) * 4u;
                        const size_t sx = static_cast<size_t>(x) * 3u;
                        // GDI+ Format24bppRgb layout is B, G, R in memory.
                        dst_row[dx + 0u] = src_row[sx + 2u];
                        dst_row[dx + 1u] = src_row[sx + 1u];
                        dst_row[dx + 2u] = src_row[sx + 0u];
                        dst_row[dx + 3u] = 255u;
                    }
                }
            }
        }
    }
    g_bitmaps.insert(bmp);
    *out_bmp = bmp;
    if (std::getenv("PROSCENIA_DEBUG_GDIP")) {
        std::fprintf(stderr, "[GDIP] CreateBitmapFromScan0 %dx%d stride=%d fmt=0x%x scan0=%p\n",
                     width, height, stride, format, scan0);
    }
    set_status(ret, kGdipOk);
}

void gdip_dispose_image(LeanclrMethodPointer, const LeanclrMethodInfo*,
                        const LeanclrStackObject* args, LeanclrStackObject* ret,
                        LeanclrException**) {
    size_t off = 0;
    void* img = nullptr;
    leanclr_get_argument(args, &off, &img, sizeof(img));
    auto* bmp = static_cast<GdipBitmap*>(img);
    if (auto it = g_bitmaps.find(bmp); it != g_bitmaps.end()) {
        g_bitmaps.erase(it);
        delete bmp;
    }
    set_status(ret, kGdipOk);
}

void gdip_get_image_width(LeanclrMethodPointer, const LeanclrMethodInfo*,
                          const LeanclrStackObject* args, LeanclrStackObject* ret,
                          LeanclrException**) {
    size_t off = 0;
    void* img = nullptr;
    uint32_t* out_w = nullptr;
    leanclr_get_argument(args, &off, &img, sizeof(img));
    leanclr_get_argument(args, &off, &out_w, sizeof(out_w));
    auto* bmp = static_cast<GdipBitmap*>(img);
    if (!out_w || !g_bitmaps.contains(bmp)) {
        set_status(ret, kGdipInvalidParameter);
        return;
    }
    *out_w = static_cast<uint32_t>(bmp->width);
    set_status(ret, kGdipOk);
}

void gdip_get_image_height(LeanclrMethodPointer, const LeanclrMethodInfo*,
                           const LeanclrStackObject* args, LeanclrStackObject* ret,
                           LeanclrException**) {
    size_t off = 0;
    void* img = nullptr;
    uint32_t* out_h = nullptr;
    leanclr_get_argument(args, &off, &img, sizeof(img));
    leanclr_get_argument(args, &off, &out_h, sizeof(out_h));
    auto* bmp = static_cast<GdipBitmap*>(img);
    if (!out_h || !g_bitmaps.contains(bmp)) {
        set_status(ret, kGdipInvalidParameter);
        return;
    }
    *out_h = static_cast<uint32_t>(bmp->height);
    set_status(ret, kGdipOk);
}

void gdip_get_image_pixel_format(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                 const LeanclrStackObject* args, LeanclrStackObject* ret,
                                 LeanclrException**) {
    size_t off = 0;
    void* img = nullptr;
    int32_t* out_fmt = nullptr;
    leanclr_get_argument(args, &off, &img, sizeof(img));
    leanclr_get_argument(args, &off, &out_fmt, sizeof(out_fmt));
    auto* bmp = static_cast<GdipBitmap*>(img);
    if (!out_fmt || !g_bitmaps.contains(bmp)) {
        set_status(ret, kGdipInvalidParameter);
        return;
    }
    *out_fmt = bmp->format;
    set_status(ret, kGdipOk);
}

void gdip_get_image_graphics_context(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                     const LeanclrStackObject* args, LeanclrStackObject* ret,
                                     LeanclrException**) {
    size_t off = 0;
    void* img = nullptr;
    void** out_g = nullptr;
    leanclr_get_argument(args, &off, &img, sizeof(img));
    leanclr_get_argument(args, &off, &out_g, sizeof(out_g));
    auto* bmp = static_cast<GdipBitmap*>(img);
    if (!out_g || !g_bitmaps.contains(bmp)) {
        set_status(ret, kGdipInvalidParameter);
        return;
    }
    auto* gfx = new (std::nothrow) GdipGraphics{bmp};
    if (!gfx) {
        set_status(ret, kGdipOutOfMemory);
        return;
    }
    g_graphics.insert(gfx);
    *out_g = gfx;
    set_status(ret, kGdipOk);
}

void gdip_delete_graphics(LeanclrMethodPointer, const LeanclrMethodInfo*,
                          const LeanclrStackObject* args, LeanclrStackObject* ret,
                          LeanclrException**) {
    size_t off = 0;
    void* g = nullptr;
    leanclr_get_argument(args, &off, &g, sizeof(g));
    auto* gfx = static_cast<GdipGraphics*>(g);
    if (auto it = g_graphics.find(gfx); it != g_graphics.end()) {
        g_graphics.erase(it);
        delete gfx;
    }
    set_status(ret, kGdipOk);
}

void gdip_draw_image_rect_i(LeanclrMethodPointer, const LeanclrMethodInfo*,
                            const LeanclrStackObject* args, LeanclrStackObject* ret,
                            LeanclrException**) {
    size_t off = 0;
    void* g = nullptr;
    void* img = nullptr;
    int32_t x = 0, y = 0, w = 0, h = 0;
    leanclr_get_argument(args, &off, &g, sizeof(g));
    leanclr_get_argument(args, &off, &img, sizeof(img));
    leanclr_get_argument(args, &off, &x, sizeof(x));
    leanclr_get_argument(args, &off, &y, sizeof(y));
    leanclr_get_argument(args, &off, &w, sizeof(w));
    leanclr_get_argument(args, &off, &h, sizeof(h));
    auto* gfx = static_cast<GdipGraphics*>(g);
    auto* src = static_cast<GdipBitmap*>(img);
    if (!g_graphics.contains(gfx) || !gfx->target || !g_bitmaps.contains(src)) {
        set_status(ret, kGdipInvalidParameter);
        return;
    }
    draw_bitmap_bilinear(*src, *gfx->target, static_cast<float>(x), static_cast<float>(y),
                         static_cast<float>(w), static_cast<float>(h));
    set_status(ret, kGdipOk);
}

void gdip_draw_image_rect_f(LeanclrMethodPointer, const LeanclrMethodInfo*,
                            const LeanclrStackObject* args, LeanclrStackObject* ret,
                            LeanclrException**) {
    size_t off = 0;
    void* g = nullptr;
    void* img = nullptr;
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
    leanclr_get_argument(args, &off, &g, sizeof(g));
    leanclr_get_argument(args, &off, &img, sizeof(img));
    leanclr_get_argument(args, &off, &x, sizeof(x));
    leanclr_get_argument(args, &off, &y, sizeof(y));
    leanclr_get_argument(args, &off, &w, sizeof(w));
    leanclr_get_argument(args, &off, &h, sizeof(h));
    auto* gfx = static_cast<GdipGraphics*>(g);
    auto* src = static_cast<GdipBitmap*>(img);
    if (!g_graphics.contains(gfx) || !gfx->target || !g_bitmaps.contains(src)) {
        set_status(ret, kGdipInvalidParameter);
        return;
    }
    draw_bitmap_bilinear(*src, *gfx->target, x, y, w, h);
    set_status(ret, kGdipOk);
}

void gdip_get_image_encoders_size(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                  const LeanclrStackObject* args, LeanclrStackObject* ret,
                                  LeanclrException**) {
    size_t off = 0;
    uint32_t* num_out = nullptr;
    uint32_t* size_out = nullptr;
    leanclr_get_argument(args, &off, &num_out, sizeof(num_out));
    leanclr_get_argument(args, &off, &size_out, sizeof(size_out));
    if (num_out) *num_out = 2u;
    if (size_out) *size_out = static_cast<uint32_t>(2u * sizeof(GdipImageCodecInfoLayout));
    set_status(ret, kGdipOk);
}

void gdip_get_image_encoders(LeanclrMethodPointer, const LeanclrMethodInfo*,
                             const LeanclrStackObject* args, LeanclrStackObject* ret,
                             LeanclrException**) {
    size_t off = 0;
    int32_t num = 0, size = 0;
    void* buf = nullptr;
    leanclr_get_argument(args, &off, &num, sizeof(num));
    leanclr_get_argument(args, &off, &size, sizeof(size));
    leanclr_get_argument(args, &off, &buf, sizeof(buf));
    if (!buf || num < 2 || size < static_cast<int32_t>(2u * sizeof(GdipImageCodecInfoLayout))) {
        set_status(ret, kGdipInvalidParameter);
        return;
    }
    static const char16_t kJpegName[] = u"Built-in JPEG Codec";
    static const char16_t kJpegDesc[] = u"JPEG";
    static const char16_t kJpegExt[] = u"*.JPG;*.JPEG;*.JPE;*.JFIF";
    static const char16_t kJpegMime[] = u"image/jpeg";
    static const char16_t kPngName[] = u"Built-in PNG Codec";
    static const char16_t kPngDesc[] = u"PNG";
    static const char16_t kPngExt[] = u"*.PNG";
    static const char16_t kPngMime[] = u"image/png";
    static const char16_t kEmpty[] = u"";

    GdipImageCodecInfoLayout codecs[2]{};
    // Public Microsoft GDI+ JPEG/PNG format and encoder GUIDs.
    codecs[0].clsid = {0x557CF401u, 0x1A04u, 0x11D3u, {0x9Au, 0x73u, 0x00u, 0x00u, 0xF8u, 0x1Eu, 0xF3u, 0x2Eu}};
    codecs[0].format_id = {0xB96B3CAEu, 0x0728u, 0x11D3u, {0x9Du, 0x7Bu, 0x00u, 0x00u, 0xF8u, 0x1Eu, 0xF3u, 0x2Eu}};
    codecs[0].codec_name = kJpegName;
    codecs[0].dll_name = kEmpty;
    codecs[0].format_description = kJpegDesc;
    codecs[0].filename_extension = kJpegExt;
    codecs[0].mime_type = kJpegMime;
    codecs[0].flags = 0x70007u;
    codecs[0].version = 1u;

    codecs[1].clsid = {0x557CF406u, 0x1A04u, 0x11D3u, {0x9Au, 0x73u, 0x00u, 0x00u, 0xF8u, 0x1Eu, 0xF3u, 0x2Eu}};
    codecs[1].format_id = {0xB96B3CAFu, 0x0728u, 0x11D3u, {0x9Du, 0x7Bu, 0x00u, 0x00u, 0xF8u, 0x1Eu, 0xF3u, 0x2Eu}};
    codecs[1].codec_name = kPngName;
    codecs[1].dll_name = kEmpty;
    codecs[1].format_description = kPngDesc;
    codecs[1].filename_extension = kPngExt;
    codecs[1].mime_type = kPngMime;
    codecs[1].flags = 0x70007u;
    codecs[1].version = 1u;

    std::memcpy(buf, codecs, sizeof(codecs));
    set_status(ret, kGdipOk);
}

void gdip_save_image_to_delegate_linux(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                       const LeanclrStackObject* args, LeanclrStackObject* ret,
                                       LeanclrException** exception) {
    size_t off = 0;
    void* img = nullptr;
    void* get_bytes = nullptr;
    void* put_bytes = nullptr;
    void* seek_del = nullptr;
    void* close_del = nullptr;
    void* size_del = nullptr;
    void* clsid_ptr = nullptr;
    void* enc_params = nullptr;
    leanclr_get_argument(args, &off, &img, sizeof(img));
    leanclr_get_argument(args, &off, &get_bytes, sizeof(get_bytes));
    leanclr_get_argument(args, &off, &put_bytes, sizeof(put_bytes));
    leanclr_get_argument(args, &off, &seek_del, sizeof(seek_del));
    leanclr_get_argument(args, &off, &close_del, sizeof(close_del));
    leanclr_get_argument(args, &off, &size_del, sizeof(size_del));
    leanclr_get_argument(args, &off, &clsid_ptr, sizeof(clsid_ptr));
    leanclr_get_argument(args, &off, &enc_params, sizeof(enc_params));
    (void)get_bytes;
    (void)seek_del;
    (void)close_del;
    (void)size_del;
    (void)clsid_ptr;
    (void)enc_params;

    auto* bmp = static_cast<GdipBitmap*>(img);
    if (!g_bitmaps.contains(bmp) || !put_bytes) {
        set_status(ret, kGdipInvalidParameter);
        return;
    }
    const std::vector<uint8_t> png = encode_png_stored(bmp->rgba.data(), bmp->width, bmp->height);
    if (std::getenv("PROSCENIA_DEBUG_GDIP")) {
        std::fprintf(stderr, "[GDIP] SaveImageToDelegate_linux %dx%d png_bytes=%zu\n",
                     bmp->width, bmp->height, png.size());
    }
    if (png.empty()) {
        set_status(ret, kGdipOutOfMemory);
        return;
    }
    auto* del = static_cast<leanclr::vm::RtDelegate*>(put_bytes);
    if (!del->method) {
        set_status(ret, kGdipInvalidParameter);
        return;
    }
    auto* target_cls = const_cast<leanclr::metadata::RtClass*>(del->klass);
    LeanclrException* ex = nullptr;
    const LeanclrMethodInfo* invoke_m =
        leanclr_get_class_method_by_name(reinterpret_cast<LeanclrClass*>(target_cls), "Invoke", &ex);
    if (!invoke_m || ex) {
        if (exception && ex) *exception = ex;
        set_status(ret, kGdipInvalidParameter);
        return;
    }
    LEANCLR_DECLARING_ALLOC_METHOD_ARGUMENT_BUFFER(abuf, aoff, invoke_m);
    LEANCLR_DECLARING_ALLOC_METHOD_RETURN_BUFFER(rbuf, invoke_m);
    void* del_ptr = put_bytes;
    void* data_ptr = const_cast<uint8_t*>(png.data());
    const int32_t data_len = static_cast<int32_t>(png.size());
    leanclr_push_argument(abuf, &aoff, &del_ptr, sizeof(del_ptr));
    leanclr_push_argument(abuf, &aoff, &data_ptr, sizeof(data_ptr));
    leanclr_push_argument(abuf, &aoff, &data_len, sizeof(data_len));
    leanclr_invoke_with_buffer(invoke_m, abuf, rbuf, &ex);
    if (ex) {
        if (exception) *exception = ex;
        set_status(ret, kGdipInvalidParameter);
        return;
    }
    set_status(ret, kGdipOk);
}

void register_all_names(const char* sym, LeanclrMethodInvoker fn) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "System.Drawing.GDIPlus::%s", sym);
    leanclr_register_pinvoke_func(buf, nullptr, fn);
    std::snprintf(buf, sizeof(buf), "gdiplus::%s", sym);
    leanclr_register_pinvoke_func(buf, nullptr, fn);
    std::snprintf(buf, sizeof(buf), "gdiplus.dll::%s", sym);
    leanclr_register_pinvoke_func(buf, nullptr, fn);
}

} // namespace

extern "C" void proscenia_leanclr_register_gdiplus_shim(void) {
    register_all_names("GdiplusStartup", gdip_startup);
    register_all_names("GdiplusShutdown", gdip_shutdown);
    register_all_names("GdipCreateBitmapFromScan0", gdip_create_bitmap_from_scan0);
    register_all_names("GdipDisposeImage", gdip_dispose_image);
    register_all_names("GdipGetImageWidth", gdip_get_image_width);
    register_all_names("GdipGetImageHeight", gdip_get_image_height);
    register_all_names("GdipGetImagePixelFormat", gdip_get_image_pixel_format);
    register_all_names("GdipGetImageGraphicsContext", gdip_get_image_graphics_context);
    register_all_names("GdipDeleteGraphics", gdip_delete_graphics);
    register_all_names("GdipSetInterpolationMode", gdip_ok_stub);
    register_all_names("GdipSetPixelOffsetMode", gdip_ok_stub);
    register_all_names("GdipSetSmoothingMode", gdip_ok_stub);
    register_all_names("GdipDrawImageRectI", gdip_draw_image_rect_i);
    register_all_names("GdipDrawImageRect", gdip_draw_image_rect_f);
    register_all_names("GdipGetImageEncodersSize", gdip_get_image_encoders_size);
    register_all_names("GdipGetImageEncoders", gdip_get_image_encoders);
    register_all_names("GdipSetVisibleClip_linux", gdip_ok_stub);
    register_all_names("GdipSaveImageToDelegate_linux", gdip_save_image_to_delegate_linux);
    leanclr_register_pinvoke_func("System.Drawing.GDIPlus::uname", nullptr, gdip_uname);
    leanclr_register_pinvoke_func("libc::uname", nullptr, gdip_uname);
    leanclr_register_pinvoke_func("libc.so::uname", nullptr, gdip_uname);
}

#else
extern "C" void proscenia_leanclr_register_gdiplus_shim(void) {}
#endif
