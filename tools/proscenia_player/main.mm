#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <QuartzCore/CAMetalLayer.h>

#include "leanclr_backend.h"
#include "steamworks_dylib_provider.hpp"
#include "proscenia/assets/asset_database.hpp"
#include "proscenia/assets/binary_reader.hpp"
#include "proscenia/assets/boot_manifests.hpp"
#include "proscenia/assets/fsb5.hpp"
#include "proscenia/assets/fsb5_vorbis_ogg.hpp"
#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/assets/player_probe.hpp"
#include "proscenia/engine/runtime.hpp"
#include "proscenia/engine/ui_layout.hpp"
#include "proscenia/engine/unity_object_bridge.hpp"
#include "proscenia/render/metal_render_backend.hpp"

#if defined(PROSCENIA_HAS_AVAUDIO)
#include "proscenia/audio/av_audio_backend.hpp"
#endif

#if defined(PROSCENIA_HAS_OPUS)
#include "ogg_opus_decoder.hpp"
#endif

#if defined(PROSCENIA_HAS_STB_VORBIS)
#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;

@interface ProsceniaPlayerView : NSView
@property (nonatomic, strong) CAMetalLayer* metalLayer;
@end

@implementation ProsceniaPlayerView
- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        self.wantsLayer = YES;
        _metalLayer = [CAMetalLayer layer];
        _metalLayer.frame = self.bounds;
        _metalLayer.contentsScale = [[NSScreen mainScreen] backingScaleFactor];
        self.layer = _metalLayer;
    }
    return self;
}
- (BOOL)wantsUpdateLayer {
    return YES;
}
- (void)layout {
    [super layout];
    if (_metalLayer) {
        _metalLayer.frame = self.bounds;
    }
}
@end

namespace {

struct BoundTexRequest {
    std::string file_key;
    int64_t path_id = 0;
    int32_t name_id = 0;
    int32_t material_id = 0;
    const proscenia::NativeAssetObject* mat_ptr = nullptr;
    int32_t w = 0;
    int32_t h = 0;
    std::string name;
};

struct GpuTextureEntry {
    proscenia::TextureHandle handle = proscenia::kNullTextureHandle;
    uint32_t width = 0;
    uint32_t height = 0;
    std::string name;
    int64_t last_frame = 0;
};

struct TextTextureEntry {
    proscenia::TextureHandle handle = proscenia::kNullTextureHandle;
    uint32_t width = 0;
    uint32_t height = 0;
};

struct UiHitEntry {
    const proscenia::NativeAssetObject* btn_comp = nullptr; // nullptr = modal raycast blocker
    bool is_pointer_only = false;
    bool is_slider = false;
    int32_t slider_dir = 0; // UnityEngine.UI.Slider.Direction: 0=L->R, 1=R->L, 2=B->T, 3=T->B.
    proscenia::Rect rect;
    proscenia::Rect value_rect; // slider track bounds used for [0, 1] normalization
    std::string name;
};

float compute_slider_norm(const proscenia::Rect& track, int32_t dir, float gx, float gy) noexcept {
    if (dir == 2 || dir == 3) {
        if (track.height <= 1.0f) return 0.0f;
        const float t = std::clamp((gy - track.y) / track.height, 0.0f, 1.0f);
        return (dir == 2) ? (1.0f - t) : t;
    }
    if (track.width <= 1.0f) return 0.0f;
    const float t = std::clamp((gx - track.x) / track.width, 0.0f, 1.0f);
    return (dir == 1) ? (1.0f - t) : t;
}

struct UiTextAlign {
    CTTextAlignment horiz = kCTTextAlignmentCenter;
    int vert = 1; // 0=Top, 1=Middle, 2=Bottom
};

proscenia::Rect intersect_rect(const proscenia::Rect& a, const proscenia::Rect& b) noexcept {
    const float x0 = std::max(a.x, b.x);
    const float y0 = std::max(a.y, b.y);
    const float x1 = std::min(a.x + a.width, b.x + b.width);
    const float y1 = std::min(a.y + a.height, b.y + b.height);
    if (x1 <= x0 || y1 <= y0) return proscenia::Rect{x0, y0, 0.0f, 0.0f};
    return proscenia::Rect{x0, y0, x1 - x0, y1 - y0};
}

struct AppInfo {
    std::string company;
    std::string product;
};

int parse_int_flag(std::string_view arg, std::string_view prefix, int fallback) {
    if (!arg.starts_with(prefix)) return fallback;
    const std::string val(arg.substr(prefix.size()));
    return std::max(0, std::atoi(val.c_str()));
}

std::string parse_str_flag(std::string_view arg, std::string_view prefix) {
    if (!arg.starts_with(prefix)) return {};
    return std::string(arg.substr(prefix.size()));
}

bool save_rgba8_png(const std::string& path, uint32_t w, uint32_t h,
                    const std::vector<uint8_t>& rgba) {
    if (w == 0u || h == 0u || rgba.size() < static_cast<size_t>(w) * static_cast<size_t>(h) * 4u) {
        return false;
    }
    @autoreleasepool {
        const fs::path p(path);
        if (p.has_parent_path()) {
            std::error_code ec;
            fs::create_directories(p.parent_path(), ec);
        }
        // NSBitmapImageRep with alpha=YES expects premultiplied RGBA unless flagged nonpremultiplied;
        // flatten against opaque alpha=255 or copy with nonpremultiplied format so RGB values match.
        NSBitmapImageRep* rep = [[NSBitmapImageRep alloc]
            initWithBitmapDataPlanes:NULL
                          pixelsWide:static_cast<NSInteger>(w)
                          pixelsHigh:static_cast<NSInteger>(h)
                       bitsPerSample:8
                     samplesPerPixel:4
                            hasAlpha:YES
                            isPlanar:NO
                      colorSpaceName:NSDeviceRGBColorSpace
                        bitmapFormat:NSBitmapFormatAlphaNonpremultiplied
                         bytesPerRow:static_cast<NSInteger>(w * 4u)
                        bitsPerPixel:32];
        if (!rep || !rep.bitmapData) return false;
        std::memcpy(rep.bitmapData, rgba.data(),
                    static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
        NSData* png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
        if (!png) return false;
        NSString* ns_path = [NSString stringWithUTF8String:path.c_str()];
        return [png writeToFile:ns_path atomically:YES] == YES;
    }
}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

AppInfo read_app_info(const std::string& data_dir, const std::string& fallback_name) {
    AppInfo info{};
    info.product = fallback_name;
    std::ifstream in(fs::path(data_dir) / "app.info");
    if (!in.is_open()) return info;
    std::string line1, line2;
    if (std::getline(in, line1)) {
        while (!line1.empty() && (line1.back() == '\r' || line1.back() == '\n')) line1.pop_back();
        info.company = std::move(line1);
    }
    if (std::getline(in, line2)) {
        while (!line2.empty() && (line2.back() == '\r' || line2.back() == '\n')) line2.pop_back();
        if (!line2.empty()) info.product = std::move(line2);
    }
    return info;
}

// Strips simple Unity/TMP markup tags so rendered CoreText stays readable.
std::string strip_rich_text_tags(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    bool in_tag = false;
    std::string tag;
    for (char ch : in) {
        if (ch == '<') {
            in_tag = true;
            tag.clear();
        } else if (ch == '>' && in_tag) {
            in_tag = false;
            const std::string low = to_lower_ascii(tag);
            if (low == "br" || low == "br/" || low == "br /") {
                out.push_back('\n');
            }
        } else if (in_tag) {
            tag.push_back(ch);
        } else {
            out.push_back(ch);
        }
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '\t' || out.back() == '\r' ||
                            out.back() == '\n')) {
        out.pop_back();
    }
    return out;
}

// Converts a Unity Z-up quaternion to clockwise screen-space rotation (radians, Y-down).
float quat_to_screen_rotation_rad(const proscenia::Quat& q) noexcept {
    const float siny_cosp = 2.0f * (q.w * q.z + q.x * q.y);
    const float cosy_cosp = 1.0f - 2.0f * (q.y * q.y + q.z * q.z);
    return -std::atan2(siny_cosp, cosy_cosp);
}

// Maps Unity TextAnchor (0..8) or TMP TextAlignmentOptions into horizontal + vertical alignment.
// Basis: public UnityEngine.TextAnchor and TMPro.TextAlignmentOptions documentation.
UiTextAlign map_text_alignment_full(int32_t unity_align, bool is_tmp) noexcept {
    UiTextAlign out{};
    if (unity_align < 0) return out;
    if (is_tmp) {
        const int32_t h = unity_align & 0xFF;
        if (h == 1) out.horiz = kCTTextAlignmentLeft;
        else if (h == 4) out.horiz = kCTTextAlignmentRight;
        else if (h == 8) out.horiz = kCTTextAlignmentJustified;
        else out.horiz = kCTTextAlignmentCenter;

        const int32_t v = unity_align & 0xFF00;
        if (v & 0x0100) out.vert = 0;      // Top
        else if (v & 0x0400) out.vert = 2; // Bottom
        else out.vert = 1;                 // Middle / Baseline / Midline / Capline
        return out;
    }
    const int32_t col = std::clamp(unity_align % 3, 0, 2);
    if (col == 0) out.horiz = kCTTextAlignmentLeft;
    else if (col == 2) out.horiz = kCTTextAlignmentRight;
    else out.horiz = kCTTextAlignmentCenter;
    out.vert = std::clamp(unity_align / 3, 0, 2);
    return out;
}

// Normalizes Unity Font / TMP_FontAsset names for fuzzy family lookup.
std::string normalize_font_key(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        if (ch == ' ' || ch == '-' || ch == '_' || ch == '.') continue;
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    if (out.size() > 3u && out.ends_with("sdf")) out.resize(out.size() - 3u);
    return out;
}

struct EmbeddedFontRegistry {
    std::vector<CTFontDescriptorRef> owned_descs;
    std::unordered_map<std::string, CTFontDescriptorRef> by_key;

    ~EmbeddedFontRegistry() {
        for (auto d : owned_descs) {
            if (d) CFRelease(d);
        }
    }

    void add_key(std::string_view raw, CTFontDescriptorRef desc) {
        if (raw.empty() || !desc) return;
        std::string k = normalize_font_key(raw);
        if (!k.empty()) by_key.emplace(std::move(k), desc);
    }

    void load_from_assets(proscenia::AssetDatabase& assets) {
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(assets.data_dir(), ec)) {
            if (ec || !entry.is_regular_file()) continue;
            const std::string fname = entry.path().filename().string();
            if (!fname.ends_with(".assets")) continue;
            auto sf_r = assets.load_file(fname);
            if (!sf_r) continue;
            const auto* sf = sf_r.value();
            for (const auto& obj : sf->file.objects) {
                if (obj.class_id != 128) continue;
                auto pl_r = sf->file.object_payload(sf->raw_bytes, obj);
                if (!pl_r) continue;
                auto fr = proscenia::decode_font(pl_r.value(), sf->file.header.big_endian);
                if (!fr || fr.value().font_data.empty()) continue;
                const auto& fa = fr.value();
                CFDataRef cf_data = CFDataCreate(kCFAllocatorDefault, fa.font_data.data(),
                                                 static_cast<CFIndex>(fa.font_data.size()));
                if (!cf_data) continue;
                CFArrayRef descs = CTFontManagerCreateFontDescriptorsFromData(cf_data);
                CFRelease(cf_data);
                if (!descs || CFArrayGetCount(descs) <= 0) {
                    if (descs) CFRelease(descs);
                    continue;
                }
                auto desc = static_cast<CTFontDescriptorRef>(CFArrayGetValueAtIndex(descs, 0));
                if (desc) {
                    CFRetain(desc);
                    owned_descs.push_back(desc);
                    add_key(fa.name, desc);
                    for (const auto& fn : fa.font_names) add_key(fn, desc);
                    if (auto ps = static_cast<CFStringRef>(
                            CTFontDescriptorCopyAttribute(desc, kCTFontNameAttribute))) {
                        char buf[256] = {};
                        if (CFStringGetCString(ps, buf, sizeof(buf), kCFStringEncodingUTF8)) {
                            add_key(buf, desc);
                        }
                        CFRelease(ps);
                    }
                    if (auto fam = static_cast<CFStringRef>(
                            CTFontDescriptorCopyAttribute(desc, kCTFontFamilyNameAttribute))) {
                        char buf[256] = {};
                        if (CFStringGetCString(fam, buf, sizeof(buf), kCFStringEncodingUTF8)) {
                            add_key(buf, desc);
                        }
                        CFRelease(fam);
                    }
                }
                CFRelease(descs);
            }
        }
    }

    CTFontRef create_font(const std::string& preferred_name, CGFloat font_px) const {
        CTFontRef sys = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, font_px, NULL);
        if (!sys) sys = CTFontCreateWithName(CFSTR("Helvetica"), font_px, NULL);
        if (preferred_name.empty()) return sys;
        auto it = by_key.find(normalize_font_key(preferred_name));
        if (it == by_key.end()) return sys;
        CTFontDescriptorRef base_desc = it->second;
        if (sys) {
            CTFontDescriptorRef sys_desc = CTFontCopyFontDescriptor(sys);
            if (sys_desc) {
                CFArrayRef cascade = CFArrayCreate(
                    kCFAllocatorDefault, reinterpret_cast<const void**>(&sys_desc), 1,
                    &kCFTypeArrayCallBacks);
                if (cascade) {
                    NSDictionary* attrs = @{
                        (__bridge NSString*)kCTFontCascadeListAttribute:
                            (__bridge NSArray*)cascade,
                    };
                    CTFontDescriptorRef with_fb = CTFontDescriptorCreateCopyWithAttributes(
                        base_desc, (__bridge CFDictionaryRef)attrs);
                    CFRelease(cascade);
                    CFRelease(sys_desc);
                    if (with_fb) {
                        CTFontRef out = CTFontCreateWithFontDescriptor(with_fb, font_px, NULL);
                        CFRelease(with_fb);
                        if (out) {
                            CFRelease(sys);
                            return out;
                        }
                    }
                } else {
                    CFRelease(sys_desc);
                }
            }
        }
        CTFontRef out = CTFontCreateWithFontDescriptor(base_desc, font_px, NULL);
        if (out) {
            if (sys) CFRelease(sys);
            return out;
        }
        return sys;
    }
};

struct TmpGlyph {
    float w = 0.0f;
    float h = 0.0f;
    float bx = 0.0f;
    float by = 0.0f;
    float adv = 0.0f;
    int32_t rx = 0;
    int32_t ry = 0;
    int32_t rw = 0;
    int32_t rh = 0;
    float scale = 1.0f;
};

struct TmpSdfFont {
    std::string name;
    std::string family;
    float pt_size = 54.0f;
    float line_height = 64.0f;
    float ascent = 48.0f;
    int32_t atlas_w = 0;
    int32_t atlas_h = 0;
    int32_t atlas_pad = 7;
    std::unordered_map<uint32_t, TmpGlyph> glyphs;
    std::unordered_map<char32_t, uint32_t> char_to_glyph;
    void* mmap_base = nullptr;
    size_t mmap_len = 0;
    const uint8_t* atlas_data = nullptr;
    std::vector<uint8_t> inline_atlas;

    ~TmpSdfFont() {
        if (mmap_base && mmap_len > 0) {
            munmap(mmap_base, mmap_len);
        }
    }

    float sample_bilinear(float fx, float fy) const noexcept {
        if (!atlas_data || atlas_w <= 0 || atlas_h <= 0) return 0.0f;
        const float cx = std::clamp(fx, 0.0f, static_cast<float>(atlas_w - 1));
        const float cy = std::clamp(fy, 0.0f, static_cast<float>(atlas_h - 1));
        const int32_t x0 = static_cast<int32_t>(cx);
        const int32_t y0 = static_cast<int32_t>(cy);
        const int32_t x1 = std::min(x0 + 1, atlas_w - 1);
        const int32_t y1 = std::min(y0 + 1, atlas_h - 1);
        const float tx = cx - static_cast<float>(x0);
        const float ty = cy - static_cast<float>(y0);
        const size_t stride = static_cast<size_t>(atlas_w);
        const float p00 = static_cast<float>(atlas_data[static_cast<size_t>(y0) * stride + static_cast<size_t>(x0)]);
        const float p10 = static_cast<float>(atlas_data[static_cast<size_t>(y0) * stride + static_cast<size_t>(x1)]);
        const float p01 = static_cast<float>(atlas_data[static_cast<size_t>(y1) * stride + static_cast<size_t>(x0)]);
        const float p11 = static_cast<float>(atlas_data[static_cast<size_t>(y1) * stride + static_cast<size_t>(x1)]);
        const float top = p00 + (p10 - p00) * tx;
        const float bot = p01 + (p11 - p01) * tx;
        return (top + (bot - top) * ty) / 255.0f;
    }

    bool decode_utf8(std::string_view utf8, std::u32string& out) const {
        out.clear();
        size_t i = 0;
        while (i < utf8.size()) {
            const uint8_t b0 = static_cast<uint8_t>(utf8[i]);
            char32_t cp = 0;
            size_t len = 1;
            if ((b0 & 0x80u) == 0u) {
                cp = b0;
            } else if ((b0 & 0xE0u) == 0xC0u && i + 1u < utf8.size()) {
                cp = ((b0 & 0x1Fu) << 6u) | (static_cast<uint8_t>(utf8[i + 1u]) & 0x3Fu);
                len = 2;
            } else if ((b0 & 0xF0u) == 0xE0u && i + 2u < utf8.size()) {
                cp = ((b0 & 0x0Fu) << 12u) |
                     ((static_cast<uint8_t>(utf8[i + 1u]) & 0x3Fu) << 6u) |
                     (static_cast<uint8_t>(utf8[i + 2u]) & 0x3Fu);
                len = 3;
            } else if ((b0 & 0xF8u) == 0xF0u && i + 3u < utf8.size()) {
                cp = ((b0 & 0x07u) << 18u) |
                     ((static_cast<uint8_t>(utf8[i + 1u]) & 0x3Fu) << 12u) |
                     ((static_cast<uint8_t>(utf8[i + 2u]) & 0x3Fu) << 6u) |
                     (static_cast<uint8_t>(utf8[i + 3u]) & 0x3Fu);
                len = 4;
            } else {
                ++i;
                continue;
            }
            i += len;
            if (cp == U'\r') continue;
            if (cp != U'\n' && cp != U' ' && cp != U'\t' && !char_to_glyph.contains(cp)) {
                return false;
            }
            out.push_back(cp);
        }
        return !out.empty();
    }

    float char_advance(char32_t cp, float scale) const noexcept {
        if (cp == U'\t') return pt_size * 1.1f * scale;
        auto it = char_to_glyph.find(cp);
        if (it == char_to_glyph.end()) {
            return (cp == U' ') ? (pt_size * 0.28f * scale) : 0.0f;
        }
        auto git = glyphs.find(it->second);
        return (git != glyphs.end()) ? (git->second.adv * scale) : 0.0f;
    }

    bool layout_lines(const std::u32string& text, float scale, float avail_w,
                      std::vector<std::u32string>& lines, std::vector<float>& line_ws) const {
        lines.clear();
        line_ws.clear();
        std::u32string cur;
        float cur_w = 0.0f;
        for (char32_t cp : text) {
            if (cp == U'\n') {
                lines.push_back(std::move(cur));
                line_ws.push_back(cur_w);
                cur.clear();
                cur_w = 0.0f;
                continue;
            }
            const float adv = char_advance(cp, scale);
            if (!cur.empty() && cur_w + adv > avail_w + 0.5f && avail_w > pt_size * scale) {
                lines.push_back(std::move(cur));
                line_ws.push_back(cur_w);
                cur.clear();
                cur_w = 0.0f;
                if (cp == U' ') continue;
            }
            cur.push_back(cp);
            cur_w += adv;
        }
        lines.push_back(std::move(cur));
        line_ws.push_back(cur_w);
        return true;
    }

    bool measure(const std::string& utf8, float px_size, float max_w, proscenia::Vec2& out) const {
        std::u32string u32;
        if (!atlas_data || !decode_utf8(utf8, u32)) return false;
        const float cur_px = std::clamp(px_size, 10.0f, 160.0f);
        const float sc = cur_px / std::max(1.0f, pt_size);
        const float lim_w = (max_w > 16.0f) ? max_w : 2048.0f;
        std::vector<std::u32string> lines;
        std::vector<float> line_ws;
        layout_lines(u32, sc, lim_w, lines, line_ws);
        float max_lw = 1.0f;
        for (float lw : line_ws) max_lw = std::max(max_lw, lw);
        const float lh = std::max(line_height, pt_size * 1.15f) * sc;
        out = proscenia::Vec2{
            std::ceil(max_lw + 8.0f),
            std::ceil(std::max<float>(lh, static_cast<float>(lines.size()) * lh) + 8.0f),
        };
        return true;
    }

    bool rasterize_rgba8(const std::string& utf8, float px_size, uint32_t max_w, uint32_t max_h,
                         CTTextAlignment align, std::vector<uint8_t>& out_pixels,
                         uint32_t& out_w, uint32_t& out_h) const {
        std::u32string u32;
        if (!atlas_data || !decode_utf8(utf8, u32)) return false;
        constexpr float kPad = 4.0f;
        const float box_w = static_cast<float>(std::max<uint32_t>(16u, max_w));
        const float box_h = static_cast<float>(std::max<uint32_t>(16u, max_h));
        const float avail_w = std::max(8.0f, box_w - kPad * 2.0f);
        const float avail_h = std::max(8.0f, box_h - kPad * 2.0f);

        float cur_px = std::clamp(px_size, 10.0f, 160.0f);
        float sc = cur_px / std::max(1.0f, pt_size);
        float lh = std::max(line_height, pt_size * 1.15f) * sc;
        std::vector<std::u32string> lines;
        std::vector<float> line_ws;
        for (int attempt = 0; attempt < 12; ++attempt) {
            sc = cur_px / std::max(1.0f, pt_size);
            lh = std::max(line_height, pt_size * 1.15f) * sc;
            layout_lines(u32, sc, avail_w, lines, line_ws);
            float max_lw = 0.0f;
            for (float lw : line_ws) max_lw = std::max(max_lw, lw);
            const float total_h = static_cast<float>(lines.size()) * lh;
            if ((max_lw <= avail_w + 0.5f && total_h <= avail_h + 0.5f) || cur_px <= 10.5f) {
                break;
            }
            cur_px = std::max(10.0f, cur_px * 0.88f);
        }
        float max_lw = 1.0f;
        for (float lw : line_ws) max_lw = std::max(max_lw, lw);
        const float total_h = std::max(lh, static_cast<float>(lines.size()) * lh);
        const uint32_t w = static_cast<uint32_t>(std::clamp<float>(
            std::ceil(max_lw + kPad * 2.0f), 8.0f, box_w));
        const uint32_t h = static_cast<uint32_t>(std::clamp<float>(
            std::ceil(total_h + kPad * 2.0f), 8.0f, box_h));
        out_w = w;
        out_h = h;
        out_pixels.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0u);

        const float pad_px = static_cast<float>(atlas_pad) * sc;
        const float aa = std::clamp(0.45f / std::max(1.0f, pad_px), 0.03f, 0.16f);
        const float edge_lo = 0.5f - aa;
        const float edge_hi = 0.5f + aa;
        const float asc_scaled = ascent * sc;
        const float inner_w = static_cast<float>(w) - kPad * 2.0f;

        for (size_t li = 0; li < lines.size(); ++li) {
            float pen_x = kPad;
            if (align == kCTTextAlignmentCenter) {
                pen_x += std::max(0.0f, (inner_w - line_ws[li]) * 0.5f);
            } else if (align == kCTTextAlignmentRight) {
                pen_x += std::max(0.0f, inner_w - line_ws[li]);
            }
            const float baseline_y = kPad + static_cast<float>(li) * lh + asc_scaled;
            for (char32_t cp : lines[li]) {
                auto cit = char_to_glyph.find(cp);
                if (cit != char_to_glyph.end()) {
                    if (auto git = glyphs.find(cit->second); git != glyphs.end()) {
                        const auto& g = git->second;
                        if (g.rw > 0 && g.rh > 0) {
                            const float gx0 = pen_x + g.bx * sc - pad_px;
                            const float gy0 = baseline_y - g.by * sc - pad_px;
                            const float gw = g.w * sc + pad_px * 2.0f;
                            const float gh = g.h * sc + pad_px * 2.0f;
                            const int32_t ix0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(gx0)));
                            const int32_t iy0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(gy0)));
                            const int32_t ix1 = std::min<int32_t>(static_cast<int32_t>(w), static_cast<int32_t>(std::ceil(gx0 + gw)));
                            const int32_t iy1 = std::min<int32_t>(static_cast<int32_t>(h), static_cast<int32_t>(std::ceil(gy0 + gh)));
                            const float u_min = static_cast<float>(g.rx - atlas_pad);
                            const float v_max = static_cast<float>(g.ry + g.rh + atlas_pad);
                            const float span_u = static_cast<float>(g.rw + atlas_pad * 2);
                            const float span_v = static_cast<float>(g.rh + atlas_pad * 2);
                            for (int32_t py = iy0; py < iy1; ++py) {
                                const float vt = (static_cast<float>(py) + 0.5f - gy0) / std::max(0.01f, gh);
                                const float sy = v_max - vt * span_v;
                                for (int32_t px = ix0; px < ix1; ++px) {
                                    const float ut = (static_cast<float>(px) + 0.5f - gx0) / std::max(0.01f, gw);
                                    const float sx = u_min + ut * span_u;
                                    const float d = sample_bilinear(sx, sy);
                                    float t = std::clamp((d - edge_lo) / (edge_hi - edge_lo), 0.0f, 1.0f);
                                    t = t * t * (3.0f - 2.0f * t);
                                    const uint8_t a = static_cast<uint8_t>(std::round(t * 255.0f));
                                    if (a == 0u) continue;
                                    const size_t o = (static_cast<size_t>(py) * static_cast<size_t>(w) +
                                                      static_cast<size_t>(px)) * 4u;
                                    out_pixels[o + 0] = 255u;
                                    out_pixels[o + 1] = 255u;
                                    out_pixels[o + 2] = 255u;
                                    out_pixels[o + 3] = std::max(out_pixels[o + 3], a);
                                }
                            }
                        }
                    }
                }
                pen_x += char_advance(cp, sc);
            }
        }
        return true;
    }
};

// Loads a TMP_FontAsset (v1.1.0) static Alpha8 SDF atlas generically via SerializedFile + resS mmap.
std::unique_ptr<TmpSdfFont> try_load_tmp_sdf_font(proscenia::AssetDatabase& assets,
                                                  const std::string& file_key,
                                                  int64_t path_id) {
    if (file_key.empty() || path_id == 0) return nullptr;
    auto sf_r = assets.load_file(file_key);
    if (!sf_r) return nullptr;
    const auto* sf = sf_r.value();
    auto ref_r = assets.find_object(*sf, path_id);
    if (!ref_r || !ref_r.value().object || ref_r.value().object->class_id != 114) return nullptr;
    const auto payload = ref_r.value().payload;
    if (payload.size() < 200u) return nullptr;

    auto read_u32 = [&](size_t o) -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, payload.data() + o, 4);
        return v;
    };
    auto read_i32 = [&](size_t o) -> int32_t {
        int32_t v = 0;
        std::memcpy(&v, payload.data() + o, 4);
        return v;
    };
    auto read_i64 = [&](size_t o) -> int64_t {
        int64_t v = 0;
        std::memcpy(&v, payload.data() + o, 8);
        return v;
    };
    auto read_f32 = [&](size_t o) -> float {
        float v = 0.0f;
        std::memcpy(&v, payload.data() + o, 4);
        return v;
    };

    const uint32_t name_len = read_u32(28u);
    if (name_len > 256u || 32u + ((name_len + 3u) & ~3u) + 80u > payload.size()) return nullptr;
    auto font = std::make_unique<TmpSdfFont>();
    font->name.assign(reinterpret_cast<const char*>(payload.data() + 32u), name_len);
    size_t r = 32u + ((name_len + 3u) & ~3u);
    const uint32_t ver_len = read_u32(r);
    if (ver_len > 32u || r + 4u + ((ver_len + 3u) & ~3u) + 80u > payload.size()) return nullptr;
    const std::string_view ver(reinterpret_cast<const char*>(payload.data() + r + 4u), ver_len);
    if (!ver.starts_with("1.1.")) return nullptr;
    r += 4u + ((ver_len + 3u) & ~3u) + 4u; // skip m_FaceIndex

    const uint32_t fam_len = read_u32(r);
    if (fam_len > 256u || r + 4u + ((fam_len + 3u) & ~3u) + 64u > payload.size()) return nullptr;
    font->family.assign(reinterpret_cast<const char*>(payload.data() + r + 4u), fam_len);
    r += 4u + ((fam_len + 3u) & ~3u);
    const uint32_t sty_len = read_u32(r);
    if (sty_len > 128u || r + 4u + ((sty_len + 3u) & ~3u) + 56u > payload.size()) return nullptr;
    r += 4u + ((sty_len + 3u) & ~3u);
    font->pt_size = read_f32(r); r += 4u;
    r += 8u; // scale, unitsPerEM
    font->line_height = read_f32(r); r += 4u;
    font->ascent = read_f32(r);

    // Locate m_AtlasTextures[0] + trailing (m_AtlasWidth, m_AtlasHeight, m_AtlasPadding) marker.
    size_t ti = 0;
    int32_t tex_fid = 0;
    int64_t tex_pid = 0;
    for (size_t off = r; off + 44u <= payload.size(); off += 4u) {
        if (read_u32(off) != 1u) continue;
        const int32_t fid = read_i32(off + 4u);
        const int64_t pid = read_i64(off + 8u);
        if (fid < 0 || fid > 16 || pid <= 0) continue;
        const int32_t aw = read_i32(off + 32u);
        const int32_t ah = read_i32(off + 36u);
        const int32_t pad = read_i32(off + 40u);
        if (read_u32(off + 16u) == 0u && read_u32(off + 20u) == 0u &&
            aw >= 256 && aw <= 16384 && ah >= 256 && ah <= 16384 &&
            (aw & (aw - 1)) == 0 && (ah & (ah - 1)) == 0 && pad >= 1 && pad <= 64) {
            ti = off + 4u;
            tex_fid = fid;
            tex_pid = pid;
            font->atlas_w = aw;
            font->atlas_h = ah;
            font->atlas_pad = pad;
            break;
        }
    }
    if (ti == 0u || tex_pid <= 0) return nullptr;

    // Walk backwards across m_CharacterTable (16B) and m_GlyphTable (52B), verifying counts.
    size_t ct_pos = ti - 4u;
    size_t chars_walked = 0;
    while (ct_pos >= 16u) {
        const uint32_t et = read_u32(ct_pos - 16u);
        const uint32_t uni = read_u32(ct_pos - 12u);
        const float sc = read_f32(ct_pos - 4u);
        if (et == 1u && uni > 0u && uni <= 0x10FFFFu && sc >= 0.1f && sc <= 10.0f) {
            ct_pos -= 16u;
            ++chars_walked;
        } else {
            break;
        }
    }
    if (chars_walked == 0u || ct_pos < 4u || read_u32(ct_pos - 4u) != chars_walked) {
        return nullptr;
    }
    size_t gt_pos = ct_pos - 4u;
    size_t glyphs_walked = 0;
    while (gt_pos >= 52u) {
        const float w = read_f32(gt_pos - 48u);
        const float h = read_f32(gt_pos - 44u);
        const int32_t rw = read_i32(gt_pos - 20u);
        const int32_t rh = read_i32(gt_pos - 16u);
        const float sc = read_f32(gt_pos - 12u);
        const int32_t aidx = read_i32(gt_pos - 8u);
        if (w >= 0.0f && w < 2000.0f && h >= 0.0f && h < 2000.0f &&
            rw >= 0 && rw < 2000 && rh >= 0 && rh < 2000 &&
            sc >= 0.1f && sc <= 10.0f && aidx >= 0 && aidx < 16) {
            gt_pos -= 52u;
            ++glyphs_walked;
        } else {
            break;
        }
    }
    if (glyphs_walked == 0u || gt_pos < 4u || read_u32(gt_pos - 4u) != glyphs_walked) {
        return nullptr;
    }

    // Resolve and mmap the Alpha8 atlas Texture2D.
    auto tex_ref = assets.resolve_pptr(*sf, proscenia::PPtr{tex_fid, tex_pid});
    if (!tex_ref || !tex_ref.value().file || !tex_ref.value().object ||
        tex_ref.value().object->class_id != 28) {
        return nullptr;
    }
    auto tmeta_r = proscenia::decode_texture2d_meta(
        tex_ref.value().payload, tex_ref.value().file->file.unity_version,
        tex_ref.value().file->file.header.big_endian);
    if (!tmeta_r || tmeta_r.value().texture_format != 1 ||
        tmeta_r.value().width != font->atlas_w || tmeta_r.value().height != font->atlas_h) {
        return nullptr;
    }
    const auto& tm = tmeta_r.value();
    const size_t need_bytes = static_cast<size_t>(font->atlas_w) * static_cast<size_t>(font->atlas_h);
    if (!tm.stream_data.path.empty() && tm.stream_data.size >= need_bytes) {
        const fs::path res_path = fs::path(assets.data_dir()) / tm.stream_data.path;
        const int fd = ::open(res_path.c_str(), O_RDONLY);
        if (fd < 0) return nullptr;
        struct stat st{};
        if (::fstat(fd, &st) != 0 ||
            static_cast<uint64_t>(st.st_size) < tm.stream_data.offset + need_bytes) {
            ::close(fd);
            return nullptr;
        }
        void* mapped = ::mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
        ::close(fd);
        if (mapped == MAP_FAILED) return nullptr;
        font->mmap_base = mapped;
        font->mmap_len = static_cast<size_t>(st.st_size);
        font->atlas_data = static_cast<const uint8_t*>(mapped) + tm.stream_data.offset;
    } else if (tm.image_data_size >= need_bytes &&
               tm.image_data_offset + need_bytes <= tex_ref.value().payload.size()) {
        font->inline_atlas.assign(
            tex_ref.value().payload.data() + tm.image_data_offset,
            tex_ref.value().payload.data() + tm.image_data_offset + need_bytes);
        font->atlas_data = font->inline_atlas.data();
    } else {
        return nullptr;
    }

    font->glyphs.reserve(glyphs_walked);
    for (size_t i = 0; i < glyphs_walked; ++i) {
        const size_t q = gt_pos + i * 52u;
        const uint32_t idx = read_u32(q);
        TmpGlyph g{};
        g.w = read_f32(q + 4u);
        g.h = read_f32(q + 8u);
        g.bx = read_f32(q + 12u);
        g.by = read_f32(q + 16u);
        g.adv = read_f32(q + 20u);
        g.rx = read_i32(q + 24u);
        g.ry = read_i32(q + 28u);
        g.rw = read_i32(q + 32u);
        g.rh = read_i32(q + 36u);
        g.scale = read_f32(q + 40u);
        font->glyphs.emplace(idx, g);
    }
    font->char_to_glyph.reserve(chars_walked);
    for (size_t i = 0; i < chars_walked; ++i) {
        const size_t q = ct_pos + i * 16u;
        const uint32_t uni = read_u32(q + 4u);
        const uint32_t gidx = read_u32(q + 8u);
        font->char_to_glyph.emplace(static_cast<char32_t>(uni), gidx);
    }
    std::printf("[FONT] loaded TMP SDF \"%s\" (%zu glyphs, %dx%d pad=%d)\n",
                font->name.c_str(), glyphs_walked, font->atlas_w, font->atlas_h, font->atlas_pad);
    return font;
}

// Measures UTF-8 text natural pixel bounds via CoreText for 2-pass layout preferred sizing.
proscenia::Vec2 measure_text_size_ct(const std::string& utf8, float px_size, float max_w,
                                  const EmbeddedFontRegistry* reg = nullptr,
                                  const std::string& font_name = {}) {
    if (utf8.empty()) return proscenia::Vec2{0.0f, 0.0f};
    NSString* ns = [[NSString alloc] initWithBytes:utf8.data()
                                            length:utf8.size()
                                          encoding:NSUTF8StringEncoding];
    if (!ns || ns.length == 0) return proscenia::Vec2{0.0f, 0.0f};
    const CGFloat font_px = static_cast<CGFloat>(std::clamp(px_size, 10.0f, 160.0f));
    CTFontRef font = reg ? reg->create_font(font_name, font_px)
                         : CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, font_px, NULL);
    if (!font) font = CTFontCreateWithName(CFSTR("Helvetica"), font_px, NULL);
    if (!font) return proscenia::Vec2{0.0f, 0.0f};
    NSDictionary* attrs = @{(__bridge NSString*)kCTFontAttributeName: (__bridge id)font};
    NSAttributedString* attr_str = [[NSAttributedString alloc] initWithString:ns attributes:attrs];
    CTFramesetterRef fs_ref =
        CTFramesetterCreateWithAttributedString((__bridge CFAttributedStringRef)attr_str);
    const CGFloat lim_w = (max_w > 16.0f) ? static_cast<CGFloat>(max_w) : 2048.0;
    CFRange fit = CFRangeMake(0, 0);
    const CGSize sz = CTFramesetterSuggestFrameSizeWithConstraints(
        fs_ref, CFRangeMake(0, static_cast<CFIndex>(attr_str.length)), NULL,
        CGSizeMake(lim_w, 4096.0), &fit);
    const CGFloat line_h = CTFontGetAscent(font) + CTFontGetDescent(font) +
                           std::max<CGFloat>(CTFontGetLeading(font), 0.0);
    CFRelease(fs_ref);
    CFRelease(font);
    return proscenia::Vec2{
        static_cast<float>(std::ceil(std::max<CGFloat>(sz.width, 1.0) + 8.0)),
        static_cast<float>(std::ceil(std::max<CGFloat>(sz.height, line_h) + 8.0)),
    };
}

// Rasterizes UTF-8 text (Latin + CJK fallback via CoreText system UI font) to white RGBA8.
// Iteratively shrinks font size when content overflows the bounding box, and reserves 4px padding
// on each side so descenders and CJK strokes are never clipped.
bool rasterize_text_rgba8(const std::string& utf8, float px_size, uint32_t max_w, uint32_t max_h,
                          CTTextAlignment align, std::vector<uint8_t>& out_pixels,
                          uint32_t& out_w, uint32_t& out_h,
                          const EmbeddedFontRegistry* reg = nullptr,
                          const std::string& font_name = {}) {
    if (utf8.empty()) return false;
    NSString* ns = [[NSString alloc] initWithBytes:utf8.data()
                                            length:utf8.size()
                                          encoding:NSUTF8StringEncoding];
    if (!ns || ns.length == 0) return false;

    constexpr CGFloat kPad = 4.0;
    const CGFloat box_w = static_cast<CGFloat>(std::max<uint32_t>(16u, max_w));
    const CGFloat box_h = static_cast<CGFloat>(std::max<uint32_t>(16u, max_h));
    const CGFloat avail_w = std::max<CGFloat>(8.0, box_w - kPad * 2.0);
    const CGFloat avail_h = std::max<CGFloat>(8.0, box_h - kPad * 2.0);

    CTTextAlignment ct_align = align;
    CTParagraphStyleSetting ps_setting{
        kCTParagraphStyleSpecifierAlignment, sizeof(ct_align), &ct_align};
    CTParagraphStyleRef pstyle = CTParagraphStyleCreate(&ps_setting, 1);
    const CGColorRef white = CGColorCreateGenericRGB(1.0, 1.0, 1.0, 1.0);

    CGFloat cur_px = static_cast<CGFloat>(std::clamp(px_size, 10.0f, 160.0f));
    CTFontRef font = nullptr;
    NSAttributedString* attr_str = nil;
    CTFramesetterRef framesetter = nullptr;
    CGSize suggested = CGSizeZero;
    CGFloat min_line_h = 0.0;

    for (int attempt = 0; attempt < 12; ++attempt) {
        if (framesetter) CFRelease(framesetter);
        if (font) CFRelease(font);
        font = reg ? reg->create_font(font_name, cur_px)
                   : CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, cur_px, NULL);
        if (!font) font = CTFontCreateWithName(CFSTR("Helvetica"), cur_px, NULL);
        if (!font) break;
        NSDictionary* attrs = @{
            (__bridge NSString*)kCTFontAttributeName: (__bridge id)font,
            (__bridge NSString*)kCTForegroundColorAttributeName: (__bridge id)white,
            (__bridge NSString*)kCTParagraphStyleAttributeName: (__bridge id)pstyle,
        };
        attr_str = [[NSAttributedString alloc] initWithString:ns attributes:attrs];
        framesetter =
            CTFramesetterCreateWithAttributedString((__bridge CFAttributedStringRef)attr_str);
        const CFIndex total_len = static_cast<CFIndex>(attr_str.length);
        CFRange fit_range = CFRangeMake(0, 0);
        suggested = CTFramesetterSuggestFrameSizeWithConstraints(
            framesetter, CFRangeMake(0, total_len), NULL, CGSizeMake(avail_w, avail_h), &fit_range);
        min_line_h = CTFontGetAscent(font) + CTFontGetDescent(font) +
                     std::max<CGFloat>(CTFontGetLeading(font), 0.0);
        const bool fits = (fit_range.length >= total_len) &&
                          (suggested.width <= avail_w + 0.5) &&
                          (std::max(suggested.height, min_line_h) <= avail_h + 0.5);
        if (fits || cur_px <= 10.5) break;
        cur_px = std::max<CGFloat>(10.0, cur_px * 0.88);
    }

    if (!font || !framesetter) {
        if (framesetter) CFRelease(framesetter);
        if (font) CFRelease(font);
        CGColorRelease(white);
        CFRelease(pstyle);
        return false;
    }

    // Re-measure unconstrained height slightly wider if wrapping still pushed past avail_h.
    CFRange final_fit = CFRangeMake(0, 0);
    const CGSize final_sz = CTFramesetterSuggestFrameSizeWithConstraints(
        framesetter, CFRangeMake(0, static_cast<CFIndex>(attr_str.length)), NULL,
        CGSizeMake(avail_w, std::max(avail_h, min_line_h)), &final_fit);

    const uint32_t w = static_cast<uint32_t>(std::clamp<CGFloat>(
        std::ceil(std::max<CGFloat>(final_sz.width + kPad * 2.0, 12.0)), 12.0,
        static_cast<CGFloat>(std::min<uint32_t>(2048u, max_w))));
    const uint32_t h = static_cast<uint32_t>(std::clamp<CGFloat>(
        std::ceil(std::max<CGFloat>(std::max(final_sz.height, min_line_h) + kPad * 2.0, 16.0)),
        16.0, static_cast<CGFloat>(std::min<uint32_t>(1024u, max_h))));

    out_pixels.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0u);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(
        out_pixels.data(), w, h, 8u, static_cast<size_t>(w) * 4u, cs,
        static_cast<uint32_t>(kCGImageAlphaPremultipliedLast) |
            static_cast<uint32_t>(kCGBitmapByteOrder32Big));
    if (ctx) {
        CGContextSetAllowsAntialiasing(ctx, true);
        CGContextSetShouldAntialias(ctx, true);
        CGContextSetShouldSmoothFonts(ctx, false);
        const CGFloat draw_w = std::max<CGFloat>(1.0, static_cast<CGFloat>(w) - kPad * 2.0);
        const CGFloat draw_h = std::max<CGFloat>(1.0, static_cast<CGFloat>(h) - kPad * 2.0);
        CGMutablePathRef path = CGPathCreateMutable();
        CGPathAddRect(path, NULL, CGRectMake(kPad, kPad, draw_w, draw_h));
        CTFrameRef frame = CTFramesetterCreateFrame(
            framesetter, CFRangeMake(0, static_cast<CFIndex>(attr_str.length)), path, NULL);
        if (frame) {
            CTFrameDraw(frame, ctx);
            CFRelease(frame);
        }
        CGPathRelease(path);
        CGContextRelease(ctx);
    }

    CGColorSpaceRelease(cs);
    CFRelease(framesetter);
    CGColorRelease(white);
    CFRelease(pstyle);
    CFRelease(font);
    out_w = w;
    out_h = h;
    return true;
}

// Maps macOS virtual keyCode / character into public UnityEngine.KeyCode integer values.
int map_nsevent_to_unity_keycode(NSEvent* ev) {
    switch (ev.keyCode) {
        case 49: return 32;  // Space
        case 36: return 13;  // Return
        case 76: return 271; // KeypadEnter
        case 53: return 27;  // Escape
        case 48: return 9;   // Tab
        case 51: return 8;   // Backspace
        case 123: return 276; // LeftArrow
        case 124: return 275; // RightArrow
        case 125: return 274; // DownArrow
        case 126: return 273; // UpArrow
        default: break;
    }
    NSString* chars = ev.charactersIgnoringModifiers;
    if (chars && chars.length > 0) {
        const unichar uc = [chars characterAtIndex:0];
        if (uc >= 'A' && uc <= 'Z') return static_cast<int>(uc - 'A' + 'a');
        if (uc >= 32 && uc < 127) return static_cast<int>(uc);
    }
    return 0;
}

#if defined(PROSCENIA_HAS_AVAUDIO) && defined(PROSCENIA_HAS_STB_VORBIS)
std::unordered_map<uint32_t, std::vector<uint8_t>> load_vorbis_headers(const std::string& dir) {
    std::unordered_map<uint32_t, std::vector<uint8_t>> out;
    if (dir.empty()) return out;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return out;
    for (const auto& ent : fs::directory_iterator(dir, ec)) {
        if (!ent.is_regular_file() || ent.path().extension() != ".bin") continue;
        const std::string stem = ent.path().stem().string();
        const uint32_t crc = static_cast<uint32_t>(std::strtoul(stem.c_str(), nullptr, 16));
        if (auto hr = proscenia::read_file_bytes(ent.path().string(), 1024u * 1024u); hr) {
            out.emplace(crc, std::move(hr.value()));
        }
    }
    return out;
}
#endif

} // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        if (argc < 3) {
            std::fprintf(stderr,
                         "Usage: proscenia_player <unity-game-dir> <bcl_dir> "
                         "[--frames=N] [--silent] [--skip-splash] [--min-loading-ms=N] "
                         "[--vorbis-headers=<dir>] [--width=1280] [--height=720] "
                         "[--dump-frame=N:<path.png>]\n");
            return 2;
        }
        const std::string game_dir = argv[1];
        const std::string bcl_dir = argv[2];
        int max_frames = 0; // 0 = run until window closes
        bool silent = false;
        bool skip_splash = false;
        bool diag_ui = false;
        std::string diag_go_name;
        std::string invoke_beh_spec;
        int min_loading_ms = 600;
        bool explicit_min_loading = false;
        std::string vorbis_dir;
        uint32_t win_w = 1280u;
        uint32_t win_h = 720u;

        std::vector<std::tuple<int, float, float>> auto_clicks;
        std::vector<std::pair<int, std::string>> dump_frames;
        for (int i = 3; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg.starts_with("--frames=")) {
                max_frames = parse_int_flag(arg, "--frames=", 0);
            } else if (arg == "--silent") {
                silent = true;
            } else if (arg == "--skip-splash") {
                skip_splash = true;
            } else if (arg == "--diag-ui") {
                diag_ui = true;
            } else if (arg.starts_with("--diag-go=")) {
                diag_go_name = parse_str_flag(arg, "--diag-go=");
            } else if (arg.starts_with("--invoke-beh=")) {
                invoke_beh_spec = parse_str_flag(arg, "--invoke-beh=");
            } else if (arg.starts_with("--dump-frame=")) {
                const std::string s = parse_str_flag(arg, "--dump-frame=");
                const auto colon = s.find(':');
                if (colon != std::string::npos && colon + 1u < s.size()) {
                    const int df = std::max(0, std::atoi(s.substr(0, colon).c_str()));
                    dump_frames.emplace_back(df, s.substr(colon + 1u));
                }
            } else if (arg.starts_with("--click-norm=")) {
                const std::string s = parse_str_flag(arg, "--click-norm=");
                int cf = 0;
                float nx = 0.5f, ny = 0.5f;
                if (std::sscanf(s.c_str(), "%d:%f,%f", &cf, &nx, &ny) == 3) {
                    auto_clicks.emplace_back(cf, nx, ny);
                }
            } else if (arg.starts_with("--min-loading-ms=")) {
                min_loading_ms = parse_int_flag(arg, "--min-loading-ms=", 600);
                explicit_min_loading = true;
            } else if (arg.starts_with("--vorbis-headers=")) {
                vorbis_dir = parse_str_flag(arg, "--vorbis-headers=");
            } else if (arg.starts_with("--width=")) {
                win_w = static_cast<uint32_t>(std::max(320, parse_int_flag(arg, "--width=", 1280)));
            } else if (arg.starts_with("--height=")) {
                win_h = static_cast<uint32_t>(std::max(240, parse_int_flag(arg, "--height=", 720)));
            }
        }
        if (skip_splash && !explicit_min_loading) {
            min_loading_ms = 0;
        }

        auto probe_r = proscenia::probe_player_directory(game_dir);
        if (!probe_r) {
            std::fprintf(stderr, "error: probe failed: %s\n", probe_r.error().message.c_str());
            return 1;
        }
        const std::string data_dir = probe_r.value().data_dir_path;
        const std::string managed_dir = (fs::path(data_dir) / "Managed").string();
        const AppInfo app_info =
            read_app_info(data_dir, fs::path(game_dir).filename().string());

        // 1. Initialize optional external Steamworks provider + script backend (strict no-JIT).
        proscenia::SteamworksDylibProvider steam_provider;
        (void)steam_provider.try_load_from_env();
        proscenia_leanclr_set_steamworks_provider(steam_provider.provider());
        struct SteamProviderDetachGuard {
            ~SteamProviderDetachGuard() { proscenia_leanclr_set_steamworks_provider(nullptr); }
        } steam_detach_guard;

        proscenia_script_host_t* host = nullptr;
        char err_buf[2048] = {};
        proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
        const auto* desc = proscenia_leanclr_backend_descriptor();
        if (desc->create_host(&host, &err) != PROSCENIA_SCRIPT_OK) {
            std::fprintf(stderr, "error: create_host failed: %s\n", err_buf);
            return 1;
        }
        proscenia::Runtime runtime(host);
        proscenia::RuntimeConfig cfg{};
        cfg.forbid_jit = true;
        cfg.managed_dir = managed_dir;
        cfg.bcl_dir = bcl_dir;
        cfg.game_data_dir = data_dir;
        if (auto r = runtime.initialize(cfg); !r) {
            std::fprintf(stderr, "error: runtime init failed: %s\n", r.error().message.c_str());
            host->vtable->destroy(host);
            return 1;
        }

        // 2. Initialize AssetDatabase and core managed assemblies.
        proscenia::AssetDatabase assets(data_dir);
        if (auto gi = assets.load_global_indices(); gi) {
            std::printf("[ASSETS] product=\"%s\" ResourceManager entries=%zu unity=%s\n",
                        app_info.product.c_str(), assets.resource_entry_count(),
                        probe_r.value().unity_version.raw.c_str());
        } else {
            std::printf("[ASSETS] load_global_indices skipped: %s\n", gi.error().message.c_str());
        }

        auto load_asm = [&](const std::string& name) -> proscenia_vm_assembly_t {
            proscenia_vm_assembly_t h = PROSCENIA_VM_HANDLE_NULL;
            err_buf[0] = '\0';
            if (host->vtable->load_assembly_bytes(host, name.c_str(), nullptr, 0, &h, &err) ==
                PROSCENIA_SCRIPT_OK) {
                runtime.register_loaded_assembly(name, h);
                return h;
            }
            return PROSCENIA_VM_HANDLE_NULL;
        };
        const proscenia_vm_assembly_t asm_core = load_asm("UnityEngine.CoreModule");
        const proscenia_vm_assembly_t asm_mscorlib = load_asm("mscorlib");

        proscenia::UnityObjectBridge obj_bridge;
        obj_bridge.set_screen_size(static_cast<int32_t>(win_w), static_cast<int32_t>(win_h));
        if (auto br = obj_bridge.register_icalls(host, &assets, asm_core); !br) {
            std::fprintf(stderr, "error: UnityObjectBridge failed: %s\n",
                         br.error().message.c_str());
            runtime.shutdown();
            host->vtable->destroy(host);
            return 1;
        }

        // 3. Open Cocoa window + attach CAMetalLayer to MetalRenderBackend.
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

        const NSRect frame = NSMakeRect(100, 100, static_cast<CGFloat>(win_w),
                                        static_cast<CGFloat>(win_h));
        NSWindow* window = [[NSWindow alloc]
            initWithContentRect:frame
                      styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                 NSWindowStyleMaskResizable)
                        backing:NSBackingStoreBuffered
                          defer:NO];
        const std::string title_str = app_info.product + " — Proscenia Player";
        window.title = [NSString stringWithUTF8String:title_str.c_str()];

        ProsceniaPlayerView* view =
            [[ProsceniaPlayerView alloc] initWithFrame:NSMakeRect(0, 0, win_w, win_h)];
        window.contentView = view;
        [window makeKeyAndOrderFront:nil];
        if (max_frames == 0) {
            [NSApp activateIgnoringOtherApps:YES];
        }

        const CGFloat scale =
            view.metalLayer.contentsScale > 0.0 ? view.metalLayer.contentsScale : 1.0;
        const uint32_t fb_w = static_cast<uint32_t>(static_cast<CGFloat>(win_w) * scale);
        const uint32_t fb_h = static_cast<uint32_t>(static_cast<CGFloat>(win_h) * scale);
        const NSWindowStyleMask windowed_style =
            (NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable);
        int32_t last_applied_fs_mode = 3;
        NSRect saved_windowed_frame = window.frame;
        obj_bridge.set_screen_mode_callback(
            [&](int32_t req_w, int32_t req_h, int32_t fs_mode) {
                std::printf("[SCREEN] SetResolution %dx%d mode=%d\n", req_w, req_h, fs_mode);
                if (max_frames > 0) {
                    // Keep automated verification runs from seizing the display with fullscreen.
                    return;
                }
                NSScreen* scr = window.screen ? window.screen : [NSScreen mainScreen];
                if (fs_mode != 3) {
                    if (last_applied_fs_mode == 3) {
                        saved_windowed_frame = window.frame;
                    }
                    window.styleMask = NSWindowStyleMaskBorderless;
                    window.level = (fs_mode == 0) ? NSMainMenuWindowLevel + 1 : NSNormalWindowLevel;
                    if (scr) {
                        [window setFrame:scr.frame display:YES];
                    }
                } else {
                    window.level = NSNormalWindowLevel;
                    window.styleMask = windowed_style;
                    const NSSize vis = scr ? scr.visibleFrame.size : NSMakeSize(1920, 1080);
                    const CGFloat max_pt_w = std::max<CGFloat>(320.0, vis.width);
                    const CGFloat max_pt_h = std::max<CGFloat>(240.0, vis.height);
                    // Preserve requested aspect ratio while clamping logical points to screen.
                    CGFloat pt_w = static_cast<CGFloat>(req_w > 0 ? req_w : 1280);
                    CGFloat pt_h = static_cast<CGFloat>(req_h > 0 ? req_h : 720);
                    const CGFloat fit = std::min({1.0, max_pt_w / pt_w, max_pt_h / pt_h});
                    pt_w = std::round(pt_w * fit);
                    pt_h = std::round(pt_h * fit);
                    if (last_applied_fs_mode != 3 && saved_windowed_frame.size.width > 0.0) {
                        [window setFrame:saved_windowed_frame display:YES];
                    }
                    [window setContentSize:NSMakeSize(pt_w, pt_h)];
                    [window center];
                }
                last_applied_fs_mode = fs_mode;
            });

        proscenia::MetalRenderBackend metal;
        if (auto r = metal.initialize(fb_w, fb_h); !r) {
            std::fprintf(stderr, "error: Metal init failed: %s\n", r.error().message.c_str());
            [window close];
            obj_bridge.release_all(host);
            runtime.shutdown();
            host->vtable->destroy(host);
            return 1;
        }
        if (auto r = metal.attach_native_layer((__bridge void*)view.metalLayer); !r) {
            std::fprintf(stderr, "error: attach_native_layer failed: %s\n",
                         r.error().message.c_str());
            metal.shutdown();
            [window close];
            obj_bridge.release_all(host);
            runtime.shutdown();
            host->vtable->destroy(host);
            return 1;
        }

        // 4. Initialize AVAudioEngineBackend + Vorbis setup headers (if enabled).
#if defined(PROSCENIA_HAS_AVAUDIO)
        proscenia::AVAudioEngineBackend audio;
        bool audio_ready = false;
        if (auto ar = audio.initialize(); ar) {
            audio_ready = true;
            std::printf("[AUDIO] AVAudioEngine ready (silent=%d)\n", silent ? 1 : 0);
        } else {
            std::printf("[AUDIO] init skipped: %s\n", ar.error().message.c_str());
        }
#endif
#if defined(PROSCENIA_HAS_AVAUDIO) && defined(PROSCENIA_HAS_STB_VORBIS)
        const auto setup_headers = load_vorbis_headers(vorbis_dir);
        std::printf("[AUDIO] loaded vorbis setup headers=%zu\n", setup_headers.size());
#endif

        // 5. Hook texture binding and audio callbacks (cleanly decoupled from engine internals).
        std::vector<BoundTexRequest> tex_queue;
        uint64_t tex_bound_events = 0;
        uint64_t tex_uploaded = 0;
        std::unordered_map<std::string, GpuTextureEntry> gpu_textures;
        std::unordered_set<std::string> failed_textures;
        auto decode_image_appkit = [](const uint8_t* raw_data, size_t raw_len, uint8_t* out_buf,
                                      int32_t out_len, int32_t stride, int32_t* out_w,
                                      int32_t* out_h) -> int {
            if (!raw_data || raw_len == 0) return 0;
            @autoreleasepool {
                NSData* data = [NSData dataWithBytesNoCopy:const_cast<uint8_t*>(raw_data)
                                                    length:raw_len
                                              freeWhenDone:NO];
                NSImage* img = [[NSImage alloc] initWithData:data];
                if (!img) return 0;
                CGImageRef cg = [img CGImageForProposedRect:nil context:nil hints:nil];
                if (!cg) return 0;
                const size_t w = CGImageGetWidth(cg);
                const size_t h = CGImageGetHeight(cg);
                if (w == 0 || h == 0 || w > 8192 || h > 8192) return 0;
                if (out_w) *out_w = static_cast<int32_t>(w);
                if (out_h) *out_h = static_cast<int32_t>(h);
                if (!out_buf) return 1;
                const int64_t row_bytes = static_cast<int64_t>(w) * 4;
                const int64_t abs_stride = stride >= 0 ? stride : -static_cast<int64_t>(stride);
                if (abs_stride < row_bytes || out_len <= 0) return 0;
                std::vector<uint8_t> tmp(w * h * 4u, 0u);
                CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
                CGContextRef ctx = CGBitmapContextCreate(
                    tmp.data(), w, h, 8, w * 4u, cs,
                    static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast) |
                        kCGBitmapByteOrder32Big);
                CGColorSpaceRelease(cs);
                if (!ctx) return 0;
                CGContextDrawImage(ctx, CGRectMake(0, 0, static_cast<CGFloat>(w),
                                                   static_cast<CGFloat>(h)),
                                   cg);
                CGContextRelease(ctx);
                // Convert premultiplied RGBA8 back to straight alpha expected by Proscenia shaders.
                for (size_t i = 0; i < tmp.size(); i += 4u) {
                    const uint32_t a = tmp[i + 3u];
                    if (a > 0u && a < 255u) {
                        tmp[i + 0u] = static_cast<uint8_t>(
                            std::min<uint32_t>(255u, (tmp[i + 0u] * 255u + a / 2u) / a));
                        tmp[i + 1u] = static_cast<uint8_t>(
                            std::min<uint32_t>(255u, (tmp[i + 1u] * 255u + a / 2u) / a));
                        tmp[i + 2u] = static_cast<uint8_t>(
                            std::min<uint32_t>(255u, (tmp[i + 2u] * 255u + a / 2u) / a));
                    }
                }
                for (size_t y = 0; y < h; ++y) {
                    uint8_t* dst = out_buf + static_cast<int64_t>(y) * stride;
                    std::memcpy(dst, tmp.data() + y * static_cast<size_t>(row_bytes),
                                static_cast<size_t>(row_bytes));
                }
                return 1;
            }
        };
        proscenia_leanclr_set_image_decoder(decode_image_appkit);
#if defined(PROSCENIA_HAS_OPUS)
        const proscenia_opus_decoder_ops_t opus_ops{
            proscenia::ogg_opus_load,
            proscenia::ogg_opus_info,
            proscenia::ogg_opus_read,
            proscenia::ogg_opus_seek,
            proscenia::ogg_opus_free,
        };
        proscenia_leanclr_set_opus_decoder(&opus_ops);
        std::printf("[AUDIO] Ogg Opus decoder enabled\n");
#endif
        obj_bridge.set_image_decode_callback(
            [decode_image_appkit](const uint8_t* raw_data, size_t raw_len, uint32_t& out_w,
                                  uint32_t& out_h, std::vector<uint8_t>& out_rgba) -> bool {
                int32_t w = 0, h = 0;
                if (!decode_image_appkit(raw_data, raw_len, nullptr, 0, 0, &w, &h) || w <= 0 ||
                    h <= 0) {
                    return false;
                }
                out_rgba.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
                const int32_t stride = w * 4;
                if (!decode_image_appkit(raw_data, raw_len, out_rgba.data(),
                                         static_cast<int32_t>(out_rgba.size()), stride, &w, &h)) {
                    out_rgba.clear();
                    return false;
                }
                out_w = static_cast<uint32_t>(w);
                out_h = static_cast<uint32_t>(h);
                return true;
            });
        std::unordered_map<std::string, TextTextureEntry> text_textures;
        std::vector<proscenia::TextureHandle> mask_rt_pool;
        uint32_t mask_rt_w = 0u;
        uint32_t mask_rt_h = 0u;
        struct CamRtEntry {
            proscenia::TextureHandle handle = proscenia::kNullTextureHandle;
            uint32_t width = 0u;
            uint32_t height = 0u;
        };
        std::unordered_map<const proscenia::NativeAssetObject*, CamRtEntry> cam_rt_gpu;
        std::string active_bg_key;
        std::vector<const proscenia::NativeAssetObject*> bg_materials;
        EmbeddedFontRegistry font_registry;
        font_registry.load_from_assets(assets);
        std::printf("[FONT] registered %zu embedded font descriptors (%zu keys)\n",
                    font_registry.owned_descs.size(), font_registry.by_key.size());
        std::unordered_map<std::string, std::unique_ptr<TmpSdfFont>> sdf_fonts;
        auto get_tmp_sdf_font = [&](const proscenia::NativeAssetObject* font_nat)
            -> const TmpSdfFont* {
            if (!font_nat || font_nat->class_id != 114 || font_nat->file_key.empty() ||
                font_nat->path_id == 0) {
                return nullptr;
            }
            const std::string fkey = font_nat->file_key + "#" + std::to_string(font_nat->path_id);
            if (auto it = sdf_fonts.find(fkey); it != sdf_fonts.end()) {
                return it->second.get();
            }
            auto loaded = try_load_tmp_sdf_font(assets, font_nat->file_key, font_nat->path_id);
            const TmpSdfFont* raw = loaded.get();
            sdf_fonts.emplace(fkey, std::move(loaded));
            return raw;
        };

        obj_bridge.set_texture_bound_callback(
            [&](const proscenia::NativeAssetObject& mat, int32_t name_id,
                const proscenia::NativeAssetObject& tex) {
                ++tex_bound_events;
                tex_queue.push_back(BoundTexRequest{
                    tex.file_key, tex.path_id, name_id, mat.instance_id,
                    (mat.instance_id != 0) ? &mat : nullptr,
                    tex.rt_width, tex.rt_height, tex.name_utf8});
            });

        uint64_t audio_play_events = 0;
        uint64_t audio_voices_started = 0;
        std::unordered_map<int32_t, uint64_t> source_voices;
        struct ActiveAudioStream {
            uint64_t voice_id = 0;
            const proscenia::NativeAssetObject* clip = nullptr;
            uint32_t channels = 2;
        };
        std::unordered_map<int32_t, ActiveAudioStream> active_streams;
        std::vector<float> stream_scratch;

        obj_bridge.set_audio_play_callback(
            [&](const proscenia::NativeAssetObject& src, const proscenia::NativeAssetObject& clip,
                bool loop, float volume, bool one_shot) {
                ++audio_play_events;
                std::printf("[AUDIO] play clip=\"%s\" (%s#%lld) len=%.2fs %dHz %dch "
                            "loop=%d vol=%.2f one_shot=%d stream=%d\n",
                            clip.name_utf8.c_str(), clip.file_key.c_str(),
                            static_cast<long long>(clip.path_id), clip.audio_length,
                            clip.audio_frequency, clip.audio_channels, loop ? 1 : 0, volume,
                            one_shot ? 1 : 0, clip.audio_is_stream ? 1 : 0);
#if defined(PROSCENIA_HAS_AVAUDIO)
                if (audio_ready && clip.file_key.empty() && clip.audio_is_stream &&
                    clip.audio_frequency > 0 && clip.audio_channels > 0) {
                    if (!one_shot) {
                        if (auto prev = source_voices.find(src.instance_id);
                            prev != source_voices.end()) {
                            audio.stop_voice(prev->second);
                            source_voices.erase(prev);
                        }
                        if (auto prev_s = active_streams.find(src.instance_id);
                            prev_s != active_streams.end()) {
                            audio.stop_voice(prev_s->second.voice_id);
                            active_streams.erase(prev_s);
                        }
                    }
                    const float eff_gain = silent ? 0.0f : std::clamp(volume, 0.0f, 1.0f);
                    auto vr = audio.create_pcm_stream(static_cast<uint32_t>(clip.audio_frequency),
                                                      static_cast<uint32_t>(clip.audio_channels),
                                                      eff_gain);
                    if (vr && vr.value() != 0u) {
                        const uint64_t vid = vr.value();
                        uint32_t prefilled = 0;
                        float peak = 0.0f;
                        for (int k = 0; k < 4; ++k) {
                            const uint32_t free_f = audio.stream_free_frames(vid);
                            if (free_f < 4096u) break;
                            if (!obj_bridge.invoke_audio_pcm_reader(host, clip, 4096u,
                                                                    stream_scratch) ||
                                stream_scratch.empty()) {
                                break;
                            }
                            for (float sample_f : stream_scratch) {
                                const float a = std::fabs(sample_f);
                                if (a > peak) peak = a;
                            }
                            audio.push_pcm_stream_f32(vid, stream_scratch);
                            prefilled += static_cast<uint32_t>(
                                stream_scratch.size() / static_cast<size_t>(clip.audio_channels));
                        }
                        if (prefilled > 0u) {
                            ++audio_voices_started;
                            if (src.instance_id != 0) {
                                active_streams[src.instance_id] = ActiveAudioStream{
                                    vid, &clip, static_cast<uint32_t>(clip.audio_channels)};
                            }
                            std::printf("[AUDIO] started stream voice=%llu %dHz %dch "
                                        "prefilled=%u peak=%.3f gain=%.2f\n",
                                        static_cast<unsigned long long>(vid), clip.audio_frequency,
                                        clip.audio_channels, prefilled, peak, eff_gain);
                        } else {
                            audio.stop_voice(vid);
                            std::printf("[AUDIO] stream prefill returned empty for \"%s\"\n",
                                        clip.name_utf8.c_str());
                        }
                    } else if (!vr) {
                        std::printf("[AUDIO] create_pcm_stream failed: %s\n",
                                    vr.error().message.c_str());
                    }
                    return;
                }
#endif
#if defined(PROSCENIA_HAS_AVAUDIO) && defined(PROSCENIA_HAS_STB_VORBIS)
                if (!audio_ready || clip.file_key.empty() || clip.path_id == 0) return;
                auto sf_r = assets.load_file(clip.file_key);
                if (!sf_r) return;
                auto ref_r = assets.find_object(*sf_r.value(), clip.path_id);
                if (!ref_r) return;
                auto meta_r = proscenia::decode_audio_clip_meta(
                    ref_r.value().payload, sf_r.value()->file.header.big_endian);
                if (!meta_r) return;
                const auto& meta = meta_r.value();
                auto slice_r = assets.read_stream_slice(meta.resource_source, meta.resource_offset,
                                                        meta.resource_size);
                if (!slice_r) {
                    std::printf("[AUDIO] stream read failed: %s\n",
                                slice_r.error().message.c_str());
                    return;
                }
                auto bank_r = proscenia::Fsb5Bank::parse(slice_r.value());
                if (!bank_r || bank_r.value().samples.empty()) {
                    std::printf("[AUDIO] FSB5 parse failed for \"%s\"\n", meta.name.c_str());
                    return;
                }
                const auto& bank = bank_r.value();
                const size_t sidx = (meta.subsound_index >= 0 &&
                                     static_cast<size_t>(meta.subsound_index) < bank.samples.size())
                                        ? static_cast<size_t>(meta.subsound_index)
                                        : 0u;
                const auto& sample = bank.samples[sidx];
                auto hit = setup_headers.find(sample.vorbis_crc32);
                if (!sample.has_vorbis_meta || hit == setup_headers.end() ||
                    bank.data_section_offset + sample.data_offset + sample.data_size >
                        slice_r.value().size()) {
                    std::printf("[AUDIO] missing vorbis header crc=0x%08x for \"%s\"\n",
                                sample.vorbis_crc32, meta.name.c_str());
                    return;
                }
                const std::span<const uint8_t> payload(
                    slice_r.value().data() + bank.data_section_offset + sample.data_offset,
                    sample.data_size);
                auto ogg_r = proscenia::rebuild_fsb5_vorbis_to_ogg(sample, payload, hit->second);
                if (!ogg_r) {
                    std::printf("[AUDIO] ogg rebuild failed: %s\n",
                                ogg_r.error().message.c_str());
                    return;
                }
                int ch = 0, rate = 0;
                short* pcm = nullptr;
                const int frames = stb_vorbis_decode_memory(
                    ogg_r.value().data(), static_cast<int>(ogg_r.value().size()), &ch, &rate, &pcm);
                if (frames <= 0 || !pcm) {
                    std::printf("[AUDIO] stb_vorbis decode failed for \"%s\"\n", meta.name.c_str());
                    return;
                }
                if (!one_shot) {
                    if (auto prev = source_voices.find(src.instance_id);
                        prev != source_voices.end()) {
                        audio.stop_voice(prev->second);
                        source_voices.erase(prev);
                    }
                }
                proscenia::PcmAudioBuffer buf{};
                buf.sample_rate = static_cast<uint32_t>(rate);
                buf.channels = static_cast<uint32_t>(ch);
                buf.samples = std::span<const int16_t>(
                    pcm, static_cast<size_t>(frames) * static_cast<size_t>(ch));
                buf.loop = loop;
                buf.gain = silent ? 0.0f : std::clamp(volume, 0.0f, 1.0f);
                auto vr = audio.play_pcm_s16(buf);
                std::free(pcm);
                if (vr) {
                    ++audio_voices_started;
                    if (!one_shot && src.instance_id != 0) {
                        source_voices[src.instance_id] = vr.value();
                    }
                    std::printf("[AUDIO] started voice=%llu rate=%d ch=%d frames=%d loop=%d "
                                "gain=%.2f\n",
                                static_cast<unsigned long long>(vr.value()), rate, ch, frames,
                                loop ? 1 : 0, buf.gain);
                } else {
                    std::printf("[AUDIO] play_pcm_s16 failed: %s\n", vr.error().message.c_str());
                }
#else
                (void)src;
                (void)one_shot;
#endif
            });

        obj_bridge.set_audio_stop_callback([&](const proscenia::NativeAssetObject& src) {
            if (auto it = source_voices.find(src.instance_id); it != source_voices.end()) {
#if defined(PROSCENIA_HAS_AVAUDIO)
                if (audio_ready) audio.stop_voice(it->second);
#endif
                source_voices.erase(it);
                std::printf("[AUDIO] stopped source=%d\n", src.instance_id);
            }
            if (auto it = active_streams.find(src.instance_id); it != active_streams.end()) {
#if defined(PROSCENIA_HAS_AVAUDIO)
                if (audio_ready) audio.stop_voice(it->second.voice_id);
#endif
                active_streams.erase(it);
                std::printf("[AUDIO] stopped stream source=%d\n", src.instance_id);
            }
        });
        obj_bridge.set_audio_volume_callback(
            [&](const proscenia::NativeAssetObject& src, float effective_volume) {
#if defined(PROSCENIA_HAS_AVAUDIO)
                if (!audio_ready || silent) return;
                const float g = std::clamp(effective_volume, 0.0f, 1.0f);
                if (auto it = source_voices.find(src.instance_id); it != source_voices.end()) {
                    audio.set_voice_gain(it->second, g);
                }
                if (auto it = active_streams.find(src.instance_id); it != active_streams.end()) {
                    audio.set_voice_gain(it->second.voice_id, g);
                }
#else
                (void)src;
                (void)effective_volume;
#endif
            });

        // 6. Wire generic UnityEngine.UnitySynchronizationContext, Awaitable, and Thread.Sleep.
        proscenia_vm_class_t cls_sync = 0, cls_aw = 0, cls_thread = 0;
        proscenia_vm_method_t m_sync_init = 0, m_sync_exec = 0;
        proscenia_vm_method_t m_aw_upd = 0, m_aw_eof = 0;
        proscenia_vm_method_t m_sleep = 0;

        if (host->vtable->find_class(host, asm_core, "UnityEngine", "UnitySynchronizationContext",
                                     &cls_sync) == PROSCENIA_SCRIPT_OK) {
            if (host->vtable->find_method(host, cls_sync, "InitializeSynchronizationContext", 0u,
                                          &m_sync_init) == PROSCENIA_SCRIPT_OK) {
                (void)host->vtable->invoke_method(host, m_sync_init, PROSCENIA_VM_HANDLE_NULL, 0u,
                                                  nullptr, nullptr, &err);
            }
            (void)host->vtable->find_method(host, cls_sync, "ExecuteTasks", 0u, &m_sync_exec);
        }
        {
            proscenia_vm_class_t cls_sc = 0;
            proscenia_vm_method_t m_cur = 0, m_set_sc = 0;
            if (host->vtable->find_class(host, asm_mscorlib, "System.Threading",
                                         "SynchronizationContext", &cls_sc) == PROSCENIA_SCRIPT_OK &&
                host->vtable->find_method(host, cls_sc, "get_Current", 0u, &m_cur) ==
                    PROSCENIA_SCRIPT_OK &&
                host->vtable->find_class(host, asm_core, "UnityEngine", "Awaitable", &cls_aw) ==
                    PROSCENIA_SCRIPT_OK) {
                (void)host->vtable->find_method(host, cls_aw, "OnUpdate", 0u, &m_aw_upd);
                (void)host->vtable->find_method(host, cls_aw, "OnEndOfFrame", 0u, &m_aw_eof);
                if (host->vtable->find_method(host, cls_aw, "SetSynchronizationContext", 1u,
                                              &m_set_sc) == PROSCENIA_SCRIPT_OK) {
                    proscenia_value_t cur_sc{};
                    if (host->vtable->invoke_method(host, m_cur, PROSCENIA_VM_HANDLE_NULL, 0u, nullptr,
                                                    &cur_sc, &err) == PROSCENIA_SCRIPT_OK &&
                        cur_sc.as.obj != PROSCENIA_VM_HANDLE_NULL) {
                        (void)host->vtable->invoke_method(host, m_set_sc, PROSCENIA_VM_HANDLE_NULL, 1u,
                                                          &cur_sc, nullptr, &err);
                    }
                }
            }
        }
        if (host->vtable->find_class(host, asm_mscorlib, "System.Threading", "Thread",
                                     &cls_thread) == PROSCENIA_SCRIPT_OK) {
            (void)host->vtable->find_method(host, cls_thread, "Sleep", 1u, &m_sleep);
        }

        // 7. Generic manifest-driven Unity player boot (RuntimeInitializeOnLoads.json + level0).
        std::vector<proscenia::RuntimeInitEntry> init_entries;
        const std::string init_json_path =
            (fs::path(data_dir) / "RuntimeInitializeOnLoads.json").string();
        if (auto ri = proscenia::load_runtime_initialize_on_loads(init_json_path); ri) {
            init_entries = std::move(ri.value());
            std::unordered_set<std::string> seen_asms;
            for (const auto& entry : init_entries) {
                if (!entry.assembly_name.empty() && seen_asms.insert(entry.assembly_name).second) {
                    (void)load_asm(entry.assembly_name);
                }
            }
            std::printf("[BOOT] RuntimeInitializeOnLoads.json entries=%zu assemblies=%zu\n",
                        init_entries.size(), seen_asms.size());
        } else {
            std::printf("[BOOT] RuntimeInitializeOnLoads.json unavailable: %s\n",
                        ri.error().message.c_str());
        }

        size_t init_invoked_total = 0;
        auto run_init_phase = [&](proscenia::RuntimeInitLoadType phase) {
            if (init_entries.empty()) return;
            auto r = runtime.dispatch_runtime_init_phase(init_entries, phase,
                                                         /*continue_on_error=*/true);
            if (r) {
                init_invoked_total += r.value();
                std::printf("[BOOT] phase=%s invoked=%zu\n",
                            proscenia::runtime_init_load_type_name(static_cast<int32_t>(phase)),
                            r.value());
            }
        };

        run_init_phase(proscenia::RuntimeInitLoadType::SubsystemRegistration);
        run_init_phase(proscenia::RuntimeInitLoadType::AfterAssembliesLoaded);
        run_init_phase(proscenia::RuntimeInitLoadType::BeforeSplashScreen);
        const size_t scene_gos = obj_bridge.materialize_scene(host, "level0");
        std::printf("[BOOT] level0 materialized GameObjects=%zu\n", scene_gos);
        run_init_phase(proscenia::RuntimeInitLoadType::BeforeSceneLoad);
        (void)runtime.step_frame(1.0f / 60.0f);
        obj_bridge.awaken_instantiated_behaviours(host);
        run_init_phase(proscenia::RuntimeInitLoadType::AfterSceneLoad);
        obj_bridge.awaken_instantiated_behaviours(host);

        // Text texture cache helper (TMP SDF atlas -> embedded TTF -> CoreText system fallback).
        auto get_or_create_text_tex = [&](const std::string& raw_text, float px_size,
                                          uint32_t max_w, uint32_t max_h,
                                          CTTextAlignment align,
                                          const proscenia::NativeAssetObject* font_nat = nullptr)
            -> const TextTextureEntry* {
            const std::string clean = strip_rich_text_tags(raw_text);
            if (clean.empty()) return nullptr;
            const std::string font_name = font_nat ? font_nat->name_utf8 : std::string{};
            const std::string norm_font = normalize_font_key(font_name);
            const bool has_ttf =
                !norm_font.empty() && font_registry.by_key.contains(norm_font);
            const TmpSdfFont* sdf = has_ttf ? nullptr : get_tmp_sdf_font(font_nat);
            const uint32_t bucket_px =
                static_cast<uint32_t>(std::clamp(std::round(px_size), 10.0f, 160.0f));
            const uint32_t bucket_w = std::max<uint32_t>(32u, (max_w + 15u) & ~15u);
            const uint32_t bucket_h = std::max<uint32_t>(24u, (max_h + 15u) & ~15u);
            const std::string key = (sdf ? ("sdf:" + sdf->name) : ("ct:" + norm_font)) + ":" +
                                    std::to_string(bucket_px) + ":" +
                                    std::to_string(static_cast<int>(align)) + ":" +
                                    std::to_string(bucket_w) + "x" + std::to_string(bucket_h) +
                                    ":" + clean;
            if (auto it = text_textures.find(key); it != text_textures.end()) {
                return &it->second;
            }
            if (text_textures.size() > 512u) {
                for (auto& [k, e] : text_textures) metal.destroy_texture(e.handle);
                text_textures.clear();
            }
            std::vector<uint8_t> pixels;
            uint32_t tw = 0, th = 0;
            bool ok = false;
            if (sdf) {
                ok = sdf->rasterize_rgba8(clean, static_cast<float>(bucket_px), bucket_w, bucket_h,
                                          align, pixels, tw, th);
            }
            if (!ok) {
                ok = rasterize_text_rgba8(clean, static_cast<float>(bucket_px), bucket_w, bucket_h,
                                          align, pixels, tw, th, &font_registry, font_name);
            }
            if (!ok) return nullptr;
            auto th_r = metal.create_texture_rgba8(tw, th, pixels);
            if (!th_r) return nullptr;
            auto [it, _] = text_textures.emplace(key, TextTextureEntry{th_r.value(), tw, th});
            return &it->second;
        };

        // 8. Main 60 FPS interactive loop.
        const auto t0 = std::chrono::steady_clock::now();
        auto last_frame_t = t0;
        constexpr double kSplashDurationMs = 1200.0;
        bool splash_active = !skip_splash;
        double splash_elapsed_ms = 0.0;
        int64_t loading_hold_until_ms = 0;
        int frame_idx = 0;
        bool quit_requested = false;
        std::vector<UiHitEntry> ui_hits;
        const proscenia::NativeAssetObject* active_slider_comp = nullptr;
        proscenia::Rect active_slider_rect{};
        int32_t active_slider_dir = 0;
        std::vector<const proscenia::NativeAssetObject*> active_pointer_comps;
        std::vector<const proscenia::NativeAssetObject*> auto_pointer_comps;
        int auto_release_frame = -1;
        std::unordered_map<std::string, proscenia::Vec2> text_size_cache;
        uint64_t button_clicks = 0;
        size_t last_ui_quads = 0;
        size_t last_ui_texts = 0;
        size_t last_buttons = 0;
        size_t last_nine_slices = 0;
        bool invoke_beh_done = false;

        while (!quit_requested && window.visible &&
               (max_frames == 0 || frame_idx < max_frames)) {
            @autoreleasepool {
                const NSSize bsz = view.bounds.size;
                const uint32_t cur_w =
                    static_cast<uint32_t>(std::max<CGFloat>(1.0, bsz.width * scale));
                const uint32_t cur_h =
                    static_cast<uint32_t>(std::max<CGFloat>(1.0, bsz.height * scale));
                obj_bridge.set_screen_size(static_cast<int32_t>(cur_w),
                                           static_cast<int32_t>(cur_h));

                auto update_mouse_coords = [&](NSEvent* ev) {
                    const NSPoint pt = [view convertPoint:ev.locationInWindow fromView:nil];
                    const float px = static_cast<float>(pt.x * scale);
                    const float py_unity = static_cast<float>(pt.y * scale);
                    obj_bridge.set_pointer_pos(px, py_unity);
                    return std::pair<float, float>{px, static_cast<float>(cur_h) - py_unity};
                };

                NSEvent* ev = nil;
                while ((ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                                untilDate:nil
                                                   inMode:NSDefaultRunLoopMode
                                                  dequeue:YES]) != nil) {
                    switch (ev.type) {
                        case NSEventTypeMouseMoved:
                        case NSEventTypeLeftMouseDragged:
                        case NSEventTypeRightMouseDragged: {
                            const auto [mx, my_top] = update_mouse_coords(ev);
                            if (ev.type == NSEventTypeLeftMouseDragged && active_slider_comp &&
                                ((active_slider_dir == 2 || active_slider_dir == 3)
                                     ? (active_slider_rect.height > 1.0f)
                                     : (active_slider_rect.width > 1.0f))) {
                                const float norm = compute_slider_norm(
                                    active_slider_rect, active_slider_dir, mx, my_top);
                                err_buf[0] = '\0';
                                (void)obj_bridge.invoke_slider_set(host, active_slider_comp, norm,
                                                                   &err);
                            }
                            break;
                        }
                        case NSEventTypeLeftMouseDown: {
                            const auto [mx, my_top] = update_mouse_coords(ev);
                            obj_bridge.set_mouse_button(0, true);
                            if (splash_active) {
                                splash_active = false;
                            } else {
                                active_slider_comp = nullptr;
                                active_pointer_comps.clear();
                                // In Unity ExecuteEvents, primary UGUI controls (Button/Toggle/
                                // Dropdown/Slider) update state (e.g. Toggle.isOn) before sibling
                                // EventTrigger / IPointerClickHandler callbacks read it.
                                for (auto it = ui_hits.rbegin(); it != ui_hits.rend(); ++it) {
                                    const auto& rc = it->rect;
                                    if (mx >= rc.x && mx <= rc.x + rc.width &&
                                        my_top >= rc.y && my_top <= rc.y + rc.height) {
                                        if (!it->btn_comp) {
                                            std::printf("[UI] Click blocked by \"%s\"\n",
                                                        it->name.c_str());
                                            break;
                                        }
                                        const auto* hit_go = it->btn_comp->owner_go;
                                        const proscenia::NativeAssetObject* primary_comp = nullptr;
                                        proscenia::Rect primary_rc = rc;
                                        proscenia::Rect primary_vrc = it->value_rect;
                                        bool primary_slider = false;
                                        int32_t primary_sdir = 0;
                                        if (!it->is_pointer_only) {
                                            primary_comp = it->btn_comp;
                                            primary_slider = it->is_slider;
                                            primary_sdir = it->slider_dir;
                                        } else if (hit_go) {
                                            for (auto it2 = it; it2 != ui_hits.rend(); ++it2) {
                                                if (!it2->btn_comp ||
                                                    it2->btn_comp->owner_go != hit_go) {
                                                    break;
                                                }
                                                if (!it2->is_pointer_only) {
                                                    const auto& r2 = it2->rect;
                                                    if (mx >= r2.x && mx <= r2.x + r2.width &&
                                                        my_top >= r2.y &&
                                                        my_top <= r2.y + r2.height) {
                                                        primary_comp = it2->btn_comp;
                                                        primary_rc = r2;
                                                        primary_vrc = it2->value_rect;
                                                        primary_slider = it2->is_slider;
                                                        primary_sdir = it2->slider_dir;
                                                        break;
                                                    }
                                                }
                                            }
                                        }
                                        if (primary_comp) {
                                            err_buf[0] = '\0';
                                            bool ok = false;
                                            if (primary_slider) {
                                                active_slider_comp = primary_comp;
                                                active_slider_rect = primary_vrc;
                                                active_slider_dir = primary_sdir;
                                                const bool has_span =
                                                    (primary_sdir == 2 || primary_sdir == 3)
                                                        ? (active_slider_rect.height > 1.0f)
                                                        : (active_slider_rect.width > 1.0f);
                                                if (has_span) {
                                                    const float vnorm = compute_slider_norm(
                                                        active_slider_rect, primary_sdir, mx,
                                                        my_top);
                                                    ok = obj_bridge.invoke_slider_set(
                                                        host, primary_comp, vnorm, &err);
                                                }
                                            } else {
                                                ok = obj_bridge.invoke_button_click(
                                                    host, primary_comp, &err);
                                            }
                                            ++button_clicks;
                                            std::printf("[UI] %s name=\"%s\" ok=%d %s\n",
                                                        primary_slider ? "Slider.value"
                                                                       : "Button.onClick",
                                                        it->name.c_str(), ok ? 1 : 0, err_buf);
                                            if (hit_go) {
                                                for (const auto* sib : hit_go->components) {
                                                    if (!sib || !sib->enabled ||
                                                        !sib->is_pointer_handler) {
                                                        continue;
                                                    }
                                                    err_buf[0] = '\0';
                                                    (void)obj_bridge.invoke_pointer_handler(
                                                        host, sib, &err, 0x3u);
                                                    active_pointer_comps.push_back(sib);
                                                }
                                            }
                                            break;
                                        }
                                        if (hit_go) {
                                            for (const auto* sib : hit_go->components) {
                                                if (!sib || !sib->enabled ||
                                                    !sib->is_pointer_handler) {
                                                    continue;
                                                }
                                                err_buf[0] = '\0';
                                                const bool ok = obj_bridge.invoke_pointer_handler(
                                                    host, sib, &err, 0x3u);
                                                active_pointer_comps.push_back(sib);
                                                ++button_clicks;
                                                std::printf("[UI] Pointer.Down name=\"%s\" ok=%d %s\n",
                                                            it->name.c_str(), ok ? 1 : 0, err_buf);
                                            }
                                            break;
                                        }
                                        err_buf[0] = '\0';
                                        const bool ok = obj_bridge.invoke_pointer_handler(
                                            host, it->btn_comp, &err, 0x3u);
                                        active_pointer_comps.push_back(it->btn_comp);
                                        ++button_clicks;
                                        std::printf("[UI] Pointer.Down name=\"%s\" ok=%d %s\n",
                                                    it->name.c_str(), ok ? 1 : 0, err_buf);
                                        break;
                                    }
                                }
                            }
                            break;
                        }
                        case NSEventTypeLeftMouseUp:
                            active_slider_comp = nullptr;
                            (void)update_mouse_coords(ev);
                            obj_bridge.set_mouse_button(0, false);
                            for (const auto* pc : active_pointer_comps) {
                                bool still_live = false;
                                for (const auto& h : ui_hits) {
                                    if (h.btn_comp == pc) {
                                        still_live = true;
                                        break;
                                    }
                                }
                                if (!still_live) continue;
                                err_buf[0] = '\0';
                                (void)obj_bridge.invoke_pointer_handler(host, pc, &err, 0xCu);
                            }
                            active_pointer_comps.clear();
                            break;
                        case NSEventTypeRightMouseDown:
                            (void)update_mouse_coords(ev);
                            obj_bridge.set_mouse_button(1, true);
                            break;
                        case NSEventTypeRightMouseUp:
                            (void)update_mouse_coords(ev);
                            obj_bridge.set_mouse_button(1, false);
                            break;
                        case NSEventTypeScrollWheel:
                            obj_bridge.set_scroll_delta(static_cast<float>(ev.scrollingDeltaX),
                                                        static_cast<float>(ev.scrollingDeltaY));
                            break;
                        case NSEventTypeKeyDown:
                            if (!ev.isARepeat) {
                                if (ev.keyCode == 53 /* Escape */) {
                                    quit_requested = true;
                                } else {
                                    if (splash_active) splash_active = false;
                                    const int kc = map_nsevent_to_unity_keycode(ev);
                                    if (kc != 0) obj_bridge.set_key(kc, true);
                                }
                            }
                            break;
                        case NSEventTypeKeyUp: {
                            const int kc = map_nsevent_to_unity_keycode(ev);
                            if (kc != 0) obj_bridge.set_key(kc, false);
                            break;
                        }
                        default:
                            break;
                    }
                    [NSApp sendEvent:ev];
                }
                if (quit_requested) break;

                const auto now = std::chrono::steady_clock::now();
                const float dt = std::clamp(
                    std::chrono::duration<float>(now - last_frame_t).count(), 1.0f / 240.0f, 0.1f);
                last_frame_t = now;
                const int64_t total_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - t0).count();

                if (splash_active) {
                    splash_elapsed_ms += static_cast<double>(dt) * 1000.0;
                    if (splash_elapsed_ms >= kSplashDurationMs) {
                        splash_active = false;
                    }
                }

                if (auto_release_frame >= 0 && frame_idx == auto_release_frame) {
                    auto_release_frame = -1;
                    obj_bridge.set_mouse_button(0, false);
                    for (const auto* pc : auto_pointer_comps) {
                        bool still_live = false;
                        for (const auto& h : ui_hits) {
                            if (h.btn_comp == pc) {
                                still_live = true;
                                break;
                            }
                        }
                        if (!still_live) continue;
                        err_buf[0] = '\0';
                        const bool ok = obj_bridge.invoke_pointer_handler(host, pc, &err, 0xCu);
                        std::printf("[UI] auto Pointer.UpClick ok=%d %s\n", ok ? 1 : 0, err_buf);
                    }
                    auto_pointer_comps.clear();
                }
                if (auto_clicks.size() > 0 && !splash_active) {
                    for (const auto& [cf, nx, ny] : auto_clicks) {
                        if (cf == frame_idx) {
                            const float cx = nx * static_cast<float>(cur_w);
                            const float cy = ny * static_cast<float>(cur_h);
                            obj_bridge.set_pointer_pos(cx, static_cast<float>(cur_h) - cy);
                            obj_bridge.set_mouse_button(0, true);
                            auto_pointer_comps.clear();
                            for (auto it = ui_hits.rbegin(); it != ui_hits.rend(); ++it) {
                                const auto& rc = it->rect;
                                if (cx >= rc.x && cx <= rc.x + rc.width && cy >= rc.y &&
                                    cy <= rc.y + rc.height) {
                                    if (!it->btn_comp) {
                                        std::printf("[UI] auto Click blocked by \"%s\"\n",
                                                    it->name.c_str());
                                        break;
                                    }
                                    const auto* hit_go = it->btn_comp->owner_go;
                                    const proscenia::NativeAssetObject* primary_comp = nullptr;
                                    proscenia::Rect primary_vrc = it->value_rect;
                                    bool primary_slider = false;
                                    int32_t primary_sdir = 0;
                                    if (!it->is_pointer_only) {
                                        primary_comp = it->btn_comp;
                                        primary_slider = it->is_slider;
                                        primary_sdir = it->slider_dir;
                                    } else if (hit_go) {
                                        for (auto it2 = it; it2 != ui_hits.rend(); ++it2) {
                                            if (!it2->btn_comp ||
                                                it2->btn_comp->owner_go != hit_go) {
                                                break;
                                            }
                                            if (!it2->is_pointer_only) {
                                                const auto& r2 = it2->rect;
                                                if (cx >= r2.x && cx <= r2.x + r2.width &&
                                                    cy >= r2.y && cy <= r2.y + r2.height) {
                                                    primary_comp = it2->btn_comp;
                                                    primary_vrc = it2->value_rect;
                                                    primary_slider = it2->is_slider;
                                                    primary_sdir = it2->slider_dir;
                                                    break;
                                                }
                                            }
                                        }
                                    }
                                    if (primary_comp) {
                                        err_buf[0] = '\0';
                                        bool ok = false;
                                        if (primary_slider) {
                                            const float norm = compute_slider_norm(
                                                primary_vrc, primary_sdir, cx, cy);
                                            ok = obj_bridge.invoke_slider_set(host, primary_comp,
                                                                              norm, &err);
                                        } else {
                                            ok = obj_bridge.invoke_button_click(host, primary_comp,
                                                                                &err);
                                        }
                                        ++button_clicks;
                                        std::printf("[UI] auto %s name=\"%s\" ok=%d %s\n",
                                                    primary_slider ? "Slider.value"
                                                                   : "Button.onClick",
                                                    it->name.c_str(), ok ? 1 : 0, err_buf);
                                        if (hit_go) {
                                            for (const auto* sib : hit_go->components) {
                                                if (!sib || !sib->enabled ||
                                                    !sib->is_pointer_handler) {
                                                    continue;
                                                }
                                                err_buf[0] = '\0';
                                                (void)obj_bridge.invoke_pointer_handler(
                                                    host, sib, &err, 0x3u);
                                                auto_pointer_comps.push_back(sib);
                                            }
                                        }
                                        auto_release_frame = frame_idx + 3;
                                        break;
                                    }
                                    if (hit_go) {
                                        for (const auto* sib : hit_go->components) {
                                            if (!sib || !sib->enabled ||
                                                !sib->is_pointer_handler) {
                                                continue;
                                            }
                                            err_buf[0] = '\0';
                                            const bool ok = obj_bridge.invoke_pointer_handler(
                                                host, sib, &err, 0x3u);
                                            auto_pointer_comps.push_back(sib);
                                            ++button_clicks;
                                            std::printf("[UI] auto Pointer.Down name=\"%s\" ok=%d %s\n",
                                                        it->name.c_str(), ok ? 1 : 0, err_buf);
                                        }
                                        auto_release_frame = frame_idx + 3;
                                        break;
                                    }
                                    err_buf[0] = '\0';
                                    const bool ok = obj_bridge.invoke_pointer_handler(
                                        host, it->btn_comp, &err, 0x3u);
                                    auto_pointer_comps.push_back(it->btn_comp);
                                    auto_release_frame = frame_idx + 3;
                                    ++button_clicks;
                                    std::printf("[UI] auto Pointer.Down name=\"%s\" ok=%d %s\n",
                                                it->name.c_str(), ok ? 1 : 0, err_buf);
                                    break;
                                }
                            }
                            if (auto_pointer_comps.empty()) {
                                auto_release_frame = frame_idx + 3;
                            }
                        }
                    }
                }

                // Release LeanCLR cooperative execution lock briefly so ThreadPool async IO runs.
                if (m_sleep != 0 && (frame_idx < 30 || (frame_idx & 15) == 0)) {
                    proscenia_value_t ms_arg{};
                    ms_arg.kind = PROSCENIA_VAL_I32;
                    ms_arg.as.i32 = (frame_idx < 10) ? 5 : 2;
                    (void)host->vtable->invoke_method(host, m_sleep, PROSCENIA_VM_HANDLE_NULL, 1u,
                                                      &ms_arg, nullptr, &err);
                }

                (void)runtime.step_frame(dt);
                obj_bridge.pump_async_operations(host);
                obj_bridge.awaken_instantiated_behaviours(host);
                obj_bridge.tick_behaviour_update(host);
                obj_bridge.tick_coroutines(host, dt);
                static int async_pump_errs = 0;
                if (m_aw_upd != 0) {
                    err_buf[0] = '\0';
                    if (host->vtable->invoke_method(host, m_aw_upd, PROSCENIA_VM_HANDLE_NULL, 0u,
                                                    nullptr, nullptr, &err) != PROSCENIA_SCRIPT_OK &&
                        async_pump_errs++ < 5) {
                        std::printf("[AW_UPD] err=%s\n", err_buf);
                    }
                }
                if (m_aw_eof != 0) {
                    err_buf[0] = '\0';
                    if (host->vtable->invoke_method(host, m_aw_eof, PROSCENIA_VM_HANDLE_NULL, 0u,
                                                    nullptr, nullptr, &err) != PROSCENIA_SCRIPT_OK &&
                        async_pump_errs++ < 5) {
                        std::printf("[AW_EOF] err=%s\n", err_buf);
                    }
                }
                if (m_sync_exec != 0) {
                    err_buf[0] = '\0';
                    if (host->vtable->invoke_method(host, m_sync_exec, PROSCENIA_VM_HANDLE_NULL, 0u,
                                                    nullptr, nullptr, &err) != PROSCENIA_SCRIPT_OK &&
                        async_pump_errs++ < 5) {
                        std::printf("[SYNC] err=%s\n", err_buf);
                    }
                }
                if (!invoke_beh_done && !invoke_beh_spec.empty() && frame_idx == 24) {
                    invoke_beh_done = true;
                    const auto colon = invoke_beh_spec.find(':');
                    if (colon != std::string::npos) {
                        const std::string tname = invoke_beh_spec.substr(0, colon);
                        const std::string mname = invoke_beh_spec.substr(colon + 1);
                        err_buf[0] = '\0';
                        const bool ok = obj_bridge.invoke_behaviour_method(
                            host, tname, mname, &err);
                        std::printf("[INVOKE] %s.%s ok=%d %s\n", tname.c_str(), mname.c_str(),
                                    ok ? 1 : 0, err_buf);
                    }
                }

                auto ensure_gpu_texture_obj =
                    [&](const proscenia::NativeAssetObject* tex_nat,
                        int name_id) -> const GpuTextureEntry* {
                    if (!tex_nat) return nullptr;
                    (void)name_id;
                    if (tex_nat->class_id == 84) {
                        auto rtit = cam_rt_gpu.find(tex_nat);
                        if (rtit == cam_rt_gpu.end() ||
                            rtit->second.handle == proscenia::kNullTextureHandle) {
                            return nullptr;
                        }
                        const std::string key =
                            "camrt#" + std::to_string(tex_nat->instance_id);
                        auto& entry = gpu_textures[key];
                        entry = GpuTextureEntry{rtit->second.handle, rtit->second.width,
                                                rtit->second.height, tex_nat->name_utf8,
                                                frame_idx};
                        return &entry;
                    }
                    if (!tex_nat->runtime_rgba.empty() && tex_nat->rt_width > 0 &&
                        tex_nat->rt_height > 0) {
                        const std::string key = "rt#" + std::to_string(tex_nat->instance_id) + "#" +
                                                std::to_string(tex_nat->runtime_tex_gen);
                        if (auto it = gpu_textures.find(key); it != gpu_textures.end()) {
                            it->second.last_frame = frame_idx;
                            return &it->second;
                        }
                        std::vector<uint8_t> flipped;
                        std::span<const uint8_t> upload_pixels = tex_nat->runtime_rgba;
                        if (tex_nat->runtime_rgba_bottom_up) {
                            const size_t w = static_cast<size_t>(tex_nat->rt_width);
                            const size_t h = static_cast<size_t>(tex_nat->rt_height);
                            const size_t rb = w * 4u;
                            if (tex_nat->runtime_rgba.size() >= rb * h) {
                                flipped.resize(rb * h);
                                for (size_t y = 0; y < h; ++y) {
                                    std::memcpy(flipped.data() + (h - 1u - y) * rb,
                                                tex_nat->runtime_rgba.data() + y * rb, rb);
                                }
                                upload_pixels = flipped;
                            }
                        }
                        auto th_r = metal.create_texture_rgba8(
                            static_cast<uint32_t>(tex_nat->rt_width),
                            static_cast<uint32_t>(tex_nat->rt_height), upload_pixels);
                        if (!th_r) return nullptr;
                        ++tex_uploaded;
                        auto [it, _] = gpu_textures.emplace(
                            key, GpuTextureEntry{
                                     th_r.value(),
                                     static_cast<uint32_t>(tex_nat->rt_width),
                                     static_cast<uint32_t>(tex_nat->rt_height),
                                     tex_nat->name_utf8,
                                     frame_idx,
                                 });
                        return &it->second;
                    }
                    return nullptr;
                };
                // Lazy Texture2D upload helper shared by Materials and UGUI Sprites/RawImages.
                auto ensure_gpu_texture = [&](const std::string& fkey, int64_t pid,
                                              int name_id) -> const GpuTextureEntry* {
                    if (fkey.empty() || pid == 0) return nullptr;
                    const std::string key = fkey + "#" + std::to_string(pid);
                    if (auto it = gpu_textures.find(key); it != gpu_textures.end()) {
                        it->second.last_frame = frame_idx;
                        return &it->second;
                    }
                    if (failed_textures.contains(key)) return nullptr;
                    auto sf_r = assets.load_file(fkey);
                    if (!sf_r) {
                        std::printf("[TEX-FAIL] %s load_file: %s\n", key.c_str(),
                                    sf_r.error().message.c_str());
                        failed_textures.insert(key);
                        return nullptr;
                    }
                    auto ref_r = assets.find_object(*sf_r.value(), pid);
                    if (!ref_r) {
                        std::printf("[TEX-FAIL] %s find_object: %s\n", key.c_str(),
                                    ref_r.error().message.c_str());
                        failed_textures.insert(key);
                        return nullptr;
                    }
                    if (ref_r.value().object && ref_r.value().object->class_id != 28) {
                        // RenderTexture (class_id=84) and other non-Texture2D refs do not carry
                        // serialized Texture2D image metadata; skip silently without [TEX-FAIL].
                        failed_textures.insert(key);
                        return nullptr;
                    }
                    auto meta_r = proscenia::decode_texture2d_meta(
                        ref_r.value().payload, sf_r.value()->file.unity_version,
                        sf_r.value()->file.header.big_endian);
                    if (!meta_r || meta_r.value().width < 1 || meta_r.value().height < 1 ||
                        meta_r.value().width > 4096 || meta_r.value().height > 4096) {
                        std::printf("[TEX-FAIL] %s meta: %s\n", key.c_str(),
                                    meta_r ? ("dim=" + std::to_string(meta_r.value().width) + "x" +
                                              std::to_string(meta_r.value().height))
                                                 .c_str()
                                           : meta_r.error().message.c_str());
                        failed_textures.insert(key);
                        return nullptr;
                    }
                    auto dec_r = assets.decode_texture_rgba8(*sf_r.value(), meta_r.value(),
                                                             ref_r.value().payload);
                    if (!dec_r) {
                        std::printf("[TEX-FAIL] %s name=\"%s\" %ux%u fmt=%s(%d): %s\n",
                                    key.c_str(), meta_r.value().name.c_str(),
                                    meta_r.value().width, meta_r.value().height,
                                    proscenia::texture_format_name(meta_r.value().texture_format),
                                    meta_r.value().texture_format,
                                    dec_r.error().message.c_str());
                        failed_textures.insert(key);
                        return nullptr;
                    }
                    auto th_r = metal.create_texture_rgba8(dec_r.value().width,
                                                           dec_r.value().height,
                                                           dec_r.value().pixels);
                    if (!th_r) {
                        failed_textures.insert(key);
                        return nullptr;
                    }
                    ++tex_uploaded;
                    auto [it, _] = gpu_textures.emplace(
                        key, GpuTextureEntry{
                                 th_r.value(),
                                 dec_r.value().width,
                                 dec_r.value().height,
                                 meta_r.value().name,
                                 frame_idx,
                             });
                    std::printf("[TEX] uploaded \"%s\" (%s) %ux%u fmt=%s name_id=%d frame=%d\n",
                                meta_r.value().name.c_str(), key.c_str(), dec_r.value().width,
                                dec_r.value().height,
                                proscenia::texture_format_name(meta_r.value().texture_format),
                                name_id, frame_idx);
                    return &it->second;
                };

                for (const auto& req : tex_queue) {
                    const auto* entry = ensure_gpu_texture(req.file_key, req.path_id, req.name_id);
                    const std::string_view pname = obj_bridge.shader_prop_name(req.name_id);
                    const bool is_bg_slot =
                        (pname == "_MainTex" || pname == "_TransitionTex" || pname.empty());
                    if (entry && is_bg_slot && entry->width >= 640u && entry->height >= 480u) {
                        active_bg_key = req.file_key + "#" + std::to_string(req.path_id);
                        if (req.mat_ptr &&
                            std::find(bg_materials.begin(), bg_materials.end(), req.mat_ptr) ==
                                bg_materials.end()) {
                            bg_materials.push_back(req.mat_ptr);
                        }
                    } else if (entry && is_bg_slot && active_bg_key.empty() &&
                               entry->width >= 256u && entry->height >= 256u) {
                        active_bg_key = req.file_key + "#" + std::to_string(req.path_id);
                        if (req.mat_ptr &&
                            std::find(bg_materials.begin(), bg_materials.end(), req.mat_ptr) ==
                                bg_materials.end()) {
                            bg_materials.push_back(req.mat_ptr);
                        }
                    }
                }
                tex_queue.clear();

#if defined(PROSCENIA_HAS_AVAUDIO)
                if (audio_ready) {
                    for (const auto& [src_id, st] : active_streams) {
                        (void)src_id;
                        if (!st.clip) continue;
                        for (int k = 0; k < 2; ++k) {
                            const uint32_t free_f = audio.stream_free_frames(st.voice_id);
                            if (free_f < 4096u) break;
                            if (!obj_bridge.invoke_audio_pcm_reader(host, *st.clip, 4096u,
                                                                    stream_scratch) ||
                                stream_scratch.empty()) {
                                break;
                            }
                            audio.push_pcm_stream_f32(st.voice_id, stream_scratch);
                        }
                    }
                    audio.update(dt);
                }
#endif

                metal.resize(cur_w, cur_h);
                bool capture_this_frame = false;
                for (const auto& [df, dp] : dump_frames) {
                    if (df == frame_idx) {
                        capture_this_frame = true;
                        break;
                    }
                }
                if (capture_this_frame) {
                    metal.request_frame_capture();
                }
                metal.begin_frame(
                    proscenia::FrameClearParams{{0.05f, 0.06f, 0.10f, 1.0f}, true, true});

                ui_hits.clear();
                const float vw = static_cast<float>(cur_w);
                const float vh = static_cast<float>(cur_h);

                if (splash_active) {
                    const double t = splash_elapsed_ms / kSplashDurationMs;
                    float alpha = 1.0f;
                    if (t < 0.25) alpha = static_cast<float>(t / 0.25);
                    else if (t > 0.75) alpha = static_cast<float>((1.0 - t) / 0.25);
                    alpha = std::clamp(alpha, 0.0f, 1.0f);

                    const float title_px = std::clamp(vh * 0.075f, 28.0f, 72.0f);
                    if (const auto* te = get_or_create_text_tex(
                            app_info.product, title_px, static_cast<uint32_t>(vw * 0.85f),
                            static_cast<uint32_t>(vh * 0.25f), kCTTextAlignmentCenter)) {
                        const float tw = static_cast<float>(te->width);
                        const float th = static_cast<float>(te->height);
                        metal.draw_quad(proscenia::QuadDrawCmd{
                            te->handle,
                            proscenia::Rect{(vw - tw) * 0.5f, vh * 0.42f - th * 0.5f, tw, th},
                            proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f},
                            proscenia::Color{0.96f, 0.97f, 1.0f, alpha},
                        });
                    }
                    const float sub_px = std::clamp(vh * 0.032f, 14.0f, 28.0f);
                    if (const auto* se = get_or_create_text_tex(
                            "Powered by Proscenia", sub_px, static_cast<uint32_t>(vw * 0.6f),
                            static_cast<uint32_t>(vh * 0.12f), kCTTextAlignmentCenter)) {
                        const float sw = static_cast<float>(se->width);
                        const float sh = static_cast<float>(se->height);
                        metal.draw_quad(proscenia::QuadDrawCmd{
                            se->handle,
                            proscenia::Rect{(vw - sw) * 0.5f, vh * 0.54f - sh * 0.5f, sw, sh},
                            proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f},
                            proscenia::Color{0.62f, 0.72f, 0.92f, alpha * 0.9f},
                        });
                    }
                } else {
                    auto draw_bg_tex = [&](const GpuTextureEntry& tex, const proscenia::Color& col) {
                        if (col.a <= 0.002f || tex.width == 0u || tex.height == 0u) return;
                        const float src_aspect =
                            static_cast<float>(tex.width) / static_cast<float>(tex.height);
                        const float dst_aspect = vw / vh;
                        float qw = vw, qh = vh, qx = 0.0f, qy = 0.0f;
                        if (src_aspect > dst_aspect) {
                            qh = vw / src_aspect;
                            qy = (vh - qh) * 0.5f;
                        } else {
                            qw = vh * src_aspect;
                            qx = (vw - qw) * 0.5f;
                        }
                        metal.draw_quad(proscenia::QuadDrawCmd{
                            tex.handle,
                            proscenia::Rect{qx, qy, qw, qh},
                            proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f},
                            col,
                        });
                    };
                    if (!bg_materials.empty()) {
                        for (const auto* mat : bg_materials) {
                            const auto* main_nat = obj_bridge.get_material_texture(mat, "_MainTex");
                            const auto* trans_nat =
                                obj_bridge.get_material_texture(mat, "_TransitionTex");
                            const float progress = std::clamp(
                                obj_bridge.get_material_float(mat, "_TransitionProgress")
                                    .value_or(0.0f),
                                0.0f, 1.0f);
                            auto tint_opt = obj_bridge.get_material_color(mat, "_TintColor");
                            if (!tint_opt) tint_opt = obj_bridge.get_material_color(mat, "_Color");
                            proscenia::Color tint =
                                tint_opt.value_or(proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f});
                            if (!tint_opt) {
                                if (auto op = obj_bridge.get_material_float(mat, "_Opacity")) {
                                    tint.a = std::clamp(op.value(), 0.0f, 1.0f);
                                }
                            }
                            tint.a = std::clamp(tint.a, 0.0f, 1.0f);
                            if (tint.a <= 0.002f) continue;
                            auto lookup_tex = [&](const proscenia::NativeAssetObject* tn)
                                -> const GpuTextureEntry* {
                                if (!tn || tn->file_key.empty() || tn->path_id == 0) return nullptr;
                                const auto* e = ensure_gpu_texture(tn->file_key, tn->path_id, -1);
                                return (e && e->width >= 256u && e->height >= 256u) ? e : nullptr;
                            };
                            const auto* main_e = lookup_tex(main_nat);
                            const auto* trans_e = lookup_tex(trans_nat);
                            if (trans_e && progress >= 0.999f) {
                                draw_bg_tex(*trans_e, tint);
                            } else if (trans_e && progress > 0.001f) {
                                if (main_e) {
                                    draw_bg_tex(*main_e,
                                                proscenia::Color{tint.r, tint.g, tint.b,
                                                              tint.a * (1.0f - progress)});
                                }
                                draw_bg_tex(*trans_e,
                                            proscenia::Color{tint.r, tint.g, tint.b,
                                                          tint.a * progress});
                            } else if (main_e) {
                                draw_bg_tex(*main_e, tint);
                            }
                        }
                    } else if (!active_bg_key.empty()) {
                        draw_bg_tex(gpu_textures.at(active_bg_key),
                                    proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f});
                    }

                    // World-space 2D MeshRenderer pass (class_id == 23, e.g. Live2D Cubism / Spine)
                    // collected per frame and interleaved with Canvases by (cam_depth, layer, order).
                    struct CamInfo {
                        const proscenia::NativeAssetObject* cam = nullptr;
                        double cx = 0.0, cy = 0.0;
                        float ortho_size = 5.0f, depth = 0.0f;
                        int32_t culling_mask = -1;
                        bool ortho = false;
                    };
                    // Double-precision column-major 4x4 transform matching Unity Y-up TRS order
                    // so BackToFrontZ deltas (~1e-5 around z=20) and 3D rotations stay exact.
                    struct Mat4d {
                        double m[16]{1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1};
                        static Mat4d trs(const proscenia::Vec3& t, const proscenia::Quat& q,
                                         const proscenia::Vec3& s) noexcept {
                            const double qx = q.x, qy = q.y, qz = q.z, qw = q.w;
                            const double xx = qx * qx, yy = qy * qy, zz = qz * qz;
                            const double xy = qx * qy, xz = qx * qz, yz = qy * qz;
                            const double wx = qw * qx, wy = qw * qy, wz = qw * qz;
                            const double sx = s.x, sy = s.y, sz = s.z;
                            Mat4d out{};
                            out.m[0] = (1.0 - 2.0 * (yy + zz)) * sx;
                            out.m[1] = (2.0 * (xy + wz)) * sx;
                            out.m[2] = (2.0 * (xz - wy)) * sx;
                            out.m[4] = (2.0 * (xy - wz)) * sy;
                            out.m[5] = (1.0 - 2.0 * (xx + zz)) * sy;
                            out.m[6] = (2.0 * (yz + wx)) * sy;
                            out.m[8] = (2.0 * (xz + wy)) * sz;
                            out.m[9] = (2.0 * (yz - wx)) * sz;
                            out.m[10] = (1.0 - 2.0 * (xx + yy)) * sz;
                            out.m[12] = t.x;
                            out.m[13] = t.y;
                            out.m[14] = t.z;
                            out.m[15] = 1.0;
                            return out;
                        }
                        static Mat4d mul(const Mat4d& a, const Mat4d& b) noexcept {
                            Mat4d out{};
                            for (int col = 0; col < 4; ++col) {
                                for (int row = 0; row < 4; ++row) {
                                    double sum = 0.0;
                                    for (int k = 0; k < 4; ++k) {
                                        sum += a.m[k * 4 + row] * b.m[col * 4 + k];
                                    }
                                    out.m[col * 4 + row] = sum;
                                }
                            }
                            return out;
                        }
                        void transform_point(double px, double py, double pz, double& ox,
                                             double& oy, double& oz) const noexcept {
                            ox = m[0] * px + m[4] * py + m[8] * pz + m[12];
                            oy = m[1] * px + m[5] * py + m[9] * pz + m[13];
                            oz = m[2] * px + m[6] * py + m[10] * pz + m[14];
                        }
                        double wx() const noexcept { return m[12]; }
                        double wy() const noexcept { return m[13]; }
                        double wz() const noexcept { return m[14]; }
                    };
                    auto compute_world_mat4d = [](const proscenia::NativeAssetObject* go) -> Mat4d {
                        std::vector<const proscenia::NativeAssetObject*> chain;
                        const auto* tr = go ? go->transform : nullptr;
                        int guard = 0;
                        while (tr && guard++ < 32) {
                            chain.push_back(tr);
                            tr = tr->parent;
                        }
                        Mat4d w{};
                        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
                            const auto* t = *it;
                            w = Mat4d::mul(
                                w, Mat4d::trs(t->local_position, t->local_rotation, t->local_scale));
                        }
                        return w;
                    };
                    auto is_hierarchy_active = [](const proscenia::NativeAssetObject* go) -> bool {
                        if (!go || !go->active_self || go->is_prefab_template) return false;
                        const auto* tr = go->transform ? go->transform->parent : nullptr;
                        int g = 0;
                        while (tr && g++ < 32) {
                            if (tr->owner_go && !tr->owner_go->active_self) return false;
                            tr = tr->parent;
                        }
                        return true;
                    };
                    std::vector<CamInfo> active_cams;
                    for (const auto& up : obj_bridge.objects()) {
                        const auto* c = up.get();
                        if (!c || c->class_id != 20 || !c->enabled || !is_hierarchy_active(c->owner_go)) {
                            continue;
                        }
                        const Mat4d wm = compute_world_mat4d(c->owner_go);
                        active_cams.push_back(CamInfo{
                            c, wm.wx(), wm.wy(),
                            (c->cam_ortho && c->cam_ortho_size > 0.01f) ? c->cam_ortho_size : 5.0f,
                            c->cam_depth, c->cam_culling_mask, c->cam_ortho});
                    }
                    struct WorldMeshItem {
                        const proscenia::NativeAssetObject* mr = nullptr;
                        const proscenia::UnityObjectBridge::NativeMeshData* md = nullptr;
                        const proscenia::NativeAssetObject* mat = nullptr;
                        const proscenia::NativeAssetObject* tex = nullptr;
                        CamInfo cam{};
                        Mat4d world{};
                        float opacity = 1.0f;
                        int32_t sort_order = 0;
                        proscenia::Color color{1.0f, 1.0f, 1.0f, 1.0f};
                        proscenia::Color multiply_color{1.0f, 1.0f, 1.0f, 1.0f};
                        proscenia::Color screen_color{0.0f, 0.0f, 0.0f, 0.0f};
                        proscenia::BlendMode blend = proscenia::BlendMode::Alpha;
                        bool invert_mask = false;
                        std::vector<const proscenia::NativeAssetObject*> mask_gos;
                        proscenia::TextureHandle mask_rt = proscenia::kNullTextureHandle;
                    };
                    auto query_cubism_drawable = [&](const proscenia::NativeAssetObject* go,
                                                     const proscenia::NativeAssetObject*& out_mesh,
                                                     const proscenia::NativeAssetObject*& out_tex,
                                                     std::optional<float>& out_opacity,
                                                     std::optional<proscenia::Color>& out_color,
                                                     proscenia::Color& out_multiply,
                                                     proscenia::Color& out_screen,
                                                     std::optional<int32_t>& out_blend,
                                                     std::optional<int32_t>& out_sort,
                                                     bool& out_invert_mask,
                                                     std::vector<const proscenia::NativeAssetObject*>& out_masks) {
                        if (!go || !host->vtable->resolve_handle ||
                            !host->vtable->get_object_class || !host->vtable->find_method ||
                            !host->vtable->invoke_method || !host->vtable->get_field_ptr) {
                            return;
                        }
                        char eb[128] = {};
                        proscenia_error_buf_t e{eb, sizeof(eb)};
                        for (const auto* cc : go->components) {
                            if (!cc || cc->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
                            const bool is_rend =
                                (cc->script_full_name.find("CubismRenderer") != std::string::npos);
                            const bool is_draw =
                                (cc->script_full_name.find("CubismDrawable") != std::string::npos);
                            if (!is_rend && !is_draw) continue;
                            proscenia_vm_object_t co = PROSCENIA_VM_HANDLE_NULL;
                            proscenia_vm_class_t ccls = PROSCENIA_VM_HANDLE_NULL;
                            if (host->vtable->resolve_handle(host, cc->gc_handle, &co) !=
                                    PROSCENIA_SCRIPT_OK ||
                                !co ||
                                host->vtable->get_object_class(host, co, &ccls) !=
                                    PROSCENIA_SCRIPT_OK ||
                                !ccls) {
                                continue;
                            }
                            auto call_obj_nat =
                                [&](const char* mn) -> const proscenia::NativeAssetObject* {
                                proscenia_vm_method_t mm = PROSCENIA_VM_HANDLE_NULL;
                                if (host->vtable->find_method(host, ccls, mn, 0u, &mm) !=
                                        PROSCENIA_SCRIPT_OK ||
                                    !mm) {
                                    return nullptr;
                                }
                                proscenia_value_t rv{};
                                if (host->vtable->invoke_method(host, mm, co, 0u, nullptr, &rv,
                                                                &e) != PROSCENIA_SCRIPT_OK ||
                                    rv.kind != PROSCENIA_VAL_OBJECT || !rv.as.obj) {
                                    return nullptr;
                                }
                                void* cp = nullptr;
                                if (host->vtable->get_field_ptr(host, rv.as.obj, "m_CachedPtr",
                                                                &cp) != PROSCENIA_SCRIPT_OK ||
                                    !cp) {
                                    return nullptr;
                                }
                                return obj_bridge.find_native(cp);
                            };
                            auto call_bool = [&](const char* mn) -> std::optional<bool> {
                                proscenia_vm_method_t mm = PROSCENIA_VM_HANDLE_NULL;
                                proscenia_value_t rv{};
                                if (host->vtable->find_method(host, ccls, mn, 0u, &mm) ==
                                        PROSCENIA_SCRIPT_OK &&
                                    mm &&
                                    host->vtable->invoke_method(host, mm, co, 0u, nullptr, &rv,
                                                                &e) == PROSCENIA_SCRIPT_OK &&
                                    rv.kind == PROSCENIA_VAL_BOOL) {
                                    return rv.as.b != 0;
                                }
                                return std::nullopt;
                            };
                            auto call_i32 = [&](const char* mn) -> std::optional<int32_t> {
                                proscenia_vm_method_t mm = PROSCENIA_VM_HANDLE_NULL;
                                proscenia_value_t rv{};
                                if (host->vtable->find_method(host, ccls, mn, 0u, &mm) ==
                                        PROSCENIA_SCRIPT_OK &&
                                    mm &&
                                    host->vtable->invoke_method(host, mm, co, 0u, nullptr, &rv,
                                                                &e) == PROSCENIA_SCRIPT_OK &&
                                    rv.kind == PROSCENIA_VAL_I32) {
                                    return rv.as.i32;
                                }
                                return std::nullopt;
                            };
                            auto call_f32 = [&](const char* mn) -> std::optional<float> {
                                proscenia_vm_method_t mm = PROSCENIA_VM_HANDLE_NULL;
                                proscenia_value_t rv{};
                                if (host->vtable->find_method(host, ccls, mn, 0u, &mm) ==
                                        PROSCENIA_SCRIPT_OK &&
                                    mm &&
                                    host->vtable->invoke_method(host, mm, co, 0u, nullptr, &rv,
                                                                &e) == PROSCENIA_SCRIPT_OK &&
                                    rv.kind == PROSCENIA_VAL_F32) {
                                    return rv.as.f32;
                                }
                                return std::nullopt;
                            };
                            auto call_col = [&](const char* mn) -> std::optional<proscenia::Color> {
                                proscenia_vm_method_t mm = PROSCENIA_VM_HANDLE_NULL;
                                proscenia_value_t rv{};
                                if (host->vtable->find_method(host, ccls, mn, 0u, &mm) ==
                                        PROSCENIA_SCRIPT_OK &&
                                    mm &&
                                    host->vtable->invoke_method(host, mm, co, 0u, nullptr, &rv,
                                                                &e) == PROSCENIA_SCRIPT_OK &&
                                    rv.kind == PROSCENIA_VAL_VEC4) {
                                    return proscenia::Color{rv.as.v4.x, rv.as.v4.y, rv.as.v4.z,
                                                         rv.as.v4.w};
                                }
                                return std::nullopt;
                            };
                            if (is_rend) {
                                if (!out_mesh) out_mesh = call_obj_nat("get_Mesh");
                                if (!out_tex) out_tex = call_obj_nat("get_MainTexture");
                                if (!out_opacity) out_opacity = call_f32("get_Opacity");
                                if (!out_color) out_color = call_col("get_Color");
                                if (auto mc = call_col("get_MultiplyColor")) out_multiply = *mc;
                                if (auto sc = call_col("get_ScreenColor")) out_screen = *sc;
                                if (!out_sort) {
                                    if (auto so = call_i32("get_SortingOrder"); so && *so != 0) {
                                        out_sort = *so;
                                    }
                                }
                            } else if (is_draw) {
                                if (!out_blend) {
                                    if (call_bool("get_BlendAdditive").value_or(false)) {
                                        out_blend = 1;
                                    } else if (call_bool("get_MultiplyBlend").value_or(false)) {
                                        out_blend = 2;
                                    }
                                }
                                out_invert_mask = call_bool("get_IsInverted").value_or(false);
                                if (host->vtable->get_array_data) {
                                    proscenia_vm_method_t mm = PROSCENIA_VM_HANDLE_NULL;
                                    proscenia_value_t rv{};
                                    if (host->vtable->find_method(host, ccls, "get_Masks", 0u,
                                                                  &mm) == PROSCENIA_SCRIPT_OK &&
                                        mm &&
                                        host->vtable->invoke_method(host, mm, co, 0u, nullptr, &rv,
                                                                    &e) == PROSCENIA_SCRIPT_OK &&
                                        rv.kind == PROSCENIA_VAL_OBJECT && rv.as.obj) {
                                        const void* adata = nullptr;
                                        size_t alen = 0, esz = 0;
                                        if (host->vtable->get_array_data(host, rv.as.obj, &adata,
                                                                         &alen, &esz) ==
                                                PROSCENIA_SCRIPT_OK &&
                                            adata && alen > 0 && esz == sizeof(uint64_t)) {
                                            const auto* objs =
                                                static_cast<const proscenia_vm_object_t*>(adata);
                                            for (size_t k = 0; k < alen; ++k) {
                                                if (!objs[k]) continue;
                                                void* cp = nullptr;
                                                if (host->vtable->get_field_ptr(
                                                        host, objs[k], "m_CachedPtr", &cp) ==
                                                        PROSCENIA_SCRIPT_OK &&
                                                    cp) {
                                                    if (const auto* dnat =
                                                            obj_bridge.find_native(cp)) {
                                                        if (dnat->owner_go) {
                                                            out_masks.push_back(dnat->owner_go);
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    };
                    std::vector<WorldMeshItem> world_meshes;
                    for (const auto& up : obj_bridge.objects()) {
                        const auto* mr = up.get();
                        if (!mr || mr->class_id != 23 || !mr->renderer_enabled ||
                            !is_hierarchy_active(mr->owner_go)) {
                            continue;
                        }
                        const auto* mesh_nat = obj_bridge.find_mesh_filter_mesh(mr->owner_go);
                        const auto* mat = obj_bridge.get_renderer_material(mr);
                        const auto* tex = obj_bridge.get_renderer_texture(mr, "_MainTex");
                        std::optional<float> opt_op = obj_bridge.get_renderer_float(mr, "_Opacity");
                        std::optional<proscenia::Color> opt_col =
                            obj_bridge.get_renderer_color(mr, "_Color");
                        proscenia::Color mult_col =
                            obj_bridge.get_renderer_color(mr, "_MultiplyColor")
                                .value_or(proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f});
                        proscenia::Color scr_col =
                            obj_bridge.get_renderer_color(mr, "_ScreenColor")
                                .value_or(proscenia::Color{0.0f, 0.0f, 0.0f, 0.0f});
                        std::optional<int32_t> opt_blend;
                        std::optional<int32_t> opt_sort;
                        bool invert_mask = false;
                        std::vector<const proscenia::NativeAssetObject*> mask_gos;
                        query_cubism_drawable(mr->owner_go, mesh_nat, tex, opt_op, opt_col,
                                              mult_col, scr_col, opt_blend, opt_sort, invert_mask,
                                              mask_gos);
                        if (!mesh_nat) continue;
                        const auto* md = obj_bridge.get_mesh_data(mesh_nat);
                        if (!md || md->positions.empty() || md->indices.size() < 3u) continue;
                        const float opacity = opt_op.value_or(1.0f);
                        if (opacity <= 0.005f) continue;
                        if (!tex || tex->class_id != 28) continue;
                        const std::string mlow = mat ? to_lower_ascii(mat->name_utf8) : "";
                        // Skip mask-only stencil/render-texture draw passes.
                        if (mlow == "mask" || mlow.find("maskbuffer") != std::string::npos) {
                            continue;
                        }
                        proscenia::BlendMode blend = proscenia::BlendMode::Alpha;
                        if (opt_blend.has_value()) {
                            if (opt_blend.value() == 1) blend = proscenia::BlendMode::Additive;
                            else if (opt_blend.value() == 2) blend = proscenia::BlendMode::Multiply;
                            else if (opt_blend.value() == 3) blend = proscenia::BlendMode::Screen;
                        } else if (mlow.find("additive") != std::string::npos) {
                            blend = proscenia::BlendMode::Additive;
                        } else if (mlow.find("multiply") != std::string::npos) {
                            blend = proscenia::BlendMode::Multiply;
                        } else if (mlow.find("screen") != std::string::npos) {
                            blend = proscenia::BlendMode::Screen;
                        }
                        const uint32_t layer_bit = 1u << (mr->owner_go->layer & 31u);
                        CamInfo chosen{};
                        bool found = false;
                        for (const auto& ci : active_cams) {
                            if ((static_cast<uint32_t>(ci.culling_mask) & layer_bit) == 0u) {
                                continue;
                            }
                            if (!found || ci.depth < chosen.depth) {
                                chosen = ci;
                                found = true;
                            }
                        }
                        if (!found) {
                            for (const auto& ci : active_cams) {
                                if (ci.ortho && (!found || ci.depth > chosen.depth)) {
                                    chosen = ci;
                                    found = true;
                                }
                            }
                        }
                        if (!found) continue;
                        const proscenia::Color col =
                            opt_col.value_or(proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f});
                        std::sort(mask_gos.begin(), mask_gos.end());
                        mask_gos.erase(std::unique(mask_gos.begin(), mask_gos.end()),
                                       mask_gos.end());
                        world_meshes.push_back(WorldMeshItem{
                            mr, md, mat, tex, chosen, compute_world_mat4d(mr->owner_go), opacity,
                            opt_sort.value_or(mr->sorting_order), col, mult_col, scr_col, blend,
                            invert_mask, std::move(mask_gos), proscenia::kNullTextureHandle});
                    }
                    std::stable_sort(world_meshes.begin(), world_meshes.end(),
                                     [](const WorldMeshItem& a, const WorldMeshItem& b) {
                                         if (std::fabs(a.cam.depth - b.cam.depth) > 1e-4f) {
                                             return a.cam.depth < b.cam.depth;
                                         }
                                         if (a.mr->sorting_layer_id != b.mr->sorting_layer_id) {
                                             return a.mr->sorting_layer_id < b.mr->sorting_layer_id;
                                         }
                                         if (a.sort_order != b.sort_order) {
                                             return a.sort_order < b.sort_order;
                                         }
                                         const double az = a.world.wz();
                                         const double bz = b.world.wz();
                                         if (std::fabs(az - bz) > 1e-9) {
                                             return az > bz;
                                         }
                                         return a.mr->instance_id < b.mr->instance_id;
                                     });
                    // Pre-render unique offscreen clipping mask sets into pooled R8 render targets
                    // so all masked meshes share exact screen-space mask textures with zero split passes.
                    struct MaskGroup {
                        const proscenia::NativeAssetObject* cam_obj = nullptr;
                        CamInfo cam{};
                        std::vector<const proscenia::NativeAssetObject*> mask_gos;
                        proscenia::TextureHandle rt = proscenia::kNullTextureHandle;
                    };
                    std::vector<MaskGroup> mask_groups;
                    for (auto& wm : world_meshes) {
                        if (wm.mask_gos.empty()) continue;
                        size_t slot = mask_groups.size();
                        for (size_t gi = 0; gi < mask_groups.size(); ++gi) {
                            if (mask_groups[gi].cam_obj == wm.cam.cam &&
                                mask_groups[gi].mask_gos == wm.mask_gos) {
                                slot = gi;
                                break;
                            }
                        }
                        if (slot == mask_groups.size()) {
                            mask_groups.push_back(
                                MaskGroup{wm.cam.cam, wm.cam, wm.mask_gos,
                                          proscenia::kNullTextureHandle});
                        }
                        wm.mask_rt = static_cast<proscenia::TextureHandle>(slot + 1u); // temp index
                    }
                    std::vector<proscenia::Vertex2D> mesh_verts;
                    if (!mask_groups.empty()) {
                        if (mask_rt_w != cur_w || mask_rt_h != cur_h) {
                            for (auto h : mask_rt_pool) metal.destroy_texture(h);
                            mask_rt_pool.clear();
                            mask_rt_w = cur_w;
                            mask_rt_h = cur_h;
                        }
                        while (mask_rt_pool.size() < mask_groups.size()) {
                            auto rtr = metal.create_render_target(cur_w, cur_h, true);
                            if (!rtr) break;
                            mask_rt_pool.push_back(rtr.value());
                        }
                        for (size_t gi = 0; gi < mask_groups.size(); ++gi) {
                            if (gi >= mask_rt_pool.size()) break;
                            auto& grp = mask_groups[gi];
                            grp.rt = mask_rt_pool[gi];
                            if (!metal.begin_render_target(grp.rt, true,
                                                           proscenia::Color{0.0f, 0.0f, 0.0f, 0.0f})) {
                                grp.rt = proscenia::kNullTextureHandle;
                                continue;
                            }
                            const double ppu = static_cast<double>(vh) /
                                               (2.0 * static_cast<double>(grp.cam.ortho_size));
                            for (const auto* mgo : grp.mask_gos) {
                                if (!mgo) continue;
                                const auto* mm_nat = obj_bridge.find_mesh_filter_mesh(mgo);
                                const auto* mtex = static_cast<const proscenia::NativeAssetObject*>(nullptr);
                                const proscenia::NativeAssetObject* mmr = nullptr;
                                for (const auto* cc : mgo->components) {
                                    if (cc && cc->class_id == 23) {
                                        mmr = cc;
                                        break;
                                    }
                                }
                                if (mmr) mtex = obj_bridge.get_renderer_texture(mmr, "_MainTex");
                                if (!mm_nat || !mtex) {
                                    std::optional<float> dop;
                                    std::optional<proscenia::Color> dcol;
                                    proscenia::Color dmc{1, 1, 1, 1}, dsc{0, 0, 0, 0};
                                    std::optional<int32_t> dbm, dso;
                                    bool dinv = false;
                                    std::vector<const proscenia::NativeAssetObject*> dm;
                                    query_cubism_drawable(mgo, mm_nat, mtex, dop, dcol, dmc, dsc,
                                                          dbm, dso, dinv, dm);
                                }
                                if (!mm_nat || !mtex || mtex->class_id != 28) continue;
                                const auto* mmd = obj_bridge.get_mesh_data(mm_nat);
                                if (!mmd || mmd->positions.empty() || mmd->indices.size() < 3u) {
                                    continue;
                                }
                                const auto* mte = ensure_gpu_texture_obj(mtex, -1);
                                if (!mte) {
                                    mte = ensure_gpu_texture(mtex->file_key, mtex->path_id, -1);
                                }
                                if (!mte) continue;
                                const Mat4d mw = compute_world_mat4d(mgo);
                                const size_t vc = mmd->positions.size();
                                const bool has_uv = (mmd->uvs.size() >= vc);
                                mesh_verts.resize(vc);
                                for (size_t vi = 0; vi < vc; ++vi) {
                                    const auto& p = mmd->positions[vi];
                                    double wx = 0.0, wy = 0.0, wz = 0.0;
                                    mw.transform_point(p.x, p.y, p.z, wx, wy, wz);
                                    const float sx =
                                        static_cast<float>(vw * 0.5 + (wx - grp.cam.cx) * ppu);
                                    const float sy =
                                        static_cast<float>(vh * 0.5 - (wy - grp.cam.cy) * ppu);
                                    const float u = has_uv ? mmd->uvs[vi].x : 0.0f;
                                    const float v = has_uv ? (1.0f - mmd->uvs[vi].y) : 0.0f;
                                    mesh_verts[vi] = proscenia::Vertex2D{
                                        sx, sy, u, v, proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f}};
                                }
                                metal.draw_indexed_triangles_ex(mte->handle, mesh_verts,
                                                                mmd->indices,
                                                                proscenia::Draw2DOptions{});
                            }
                            metal.end_render_target();
                        }
                        for (auto& wm : world_meshes) {
                            if (wm.mask_rt != proscenia::kNullTextureHandle) {
                                const size_t gi = static_cast<size_t>(wm.mask_rt - 1u);
                                wm.mask_rt = (gi < mask_groups.size())
                                                 ? mask_groups[gi].rt
                                                 : proscenia::kNullTextureHandle;
                            }
                        }
                    }
                    size_t next_world_mesh = 0;
                    auto draw_world_mesh_to = [&](const WorldMeshItem& wm, float target_w,
                                                  float target_h) {
                        const auto* te = ensure_gpu_texture_obj(wm.tex, -1);
                        if (!te) {
                            te = ensure_gpu_texture(wm.tex->file_key, wm.tex->path_id, -1);
                        }
                        if (!te) return;
                        const double ppu = static_cast<double>(target_h) /
                                           (2.0 * static_cast<double>(wm.cam.ortho_size));
                        const size_t vc = wm.md->positions.size();
                        const bool has_uv = (wm.md->uvs.size() >= vc);
                        const bool has_col = (wm.md->colors.size() >= vc);
                        mesh_verts.resize(vc);
                        for (size_t vi = 0; vi < vc; ++vi) {
                            const auto& p = wm.md->positions[vi];
                            double wx = 0.0, wy = 0.0, wz = 0.0;
                            wm.world.transform_point(p.x, p.y, p.z, wx, wy, wz);
                            const float sx =
                                static_cast<float>(target_w * 0.5 + (wx - wm.cam.cx) * ppu);
                            const float sy =
                                static_cast<float>(target_h * 0.5 - (wy - wm.cam.cy) * ppu);
                            const float u = has_uv ? wm.md->uvs[vi].x : 0.0f;
                            const float v = has_uv ? (1.0f - wm.md->uvs[vi].y) : 0.0f;
                            const proscenia::Color vc_col =
                                has_col ? wm.md->colors[vi]
                                        : proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f};
                            mesh_verts[vi] = proscenia::Vertex2D{
                                sx, sy, u, v,
                                proscenia::Color{wm.color.r * vc_col.r, wm.color.g * vc_col.g,
                                              wm.color.b * vc_col.b,
                                              wm.color.a * vc_col.a * wm.opacity}};
                        }
                        proscenia::Draw2DOptions opts{};
                        opts.blend = wm.blend;
                        opts.multiply_color = wm.multiply_color;
                        opts.screen_color = wm.screen_color;
                        opts.premultiplied_texture = false;
                        opts.mask_texture = wm.mask_rt;
                        opts.invert_mask = wm.invert_mask;
                        metal.draw_indexed_triangles_ex(te->handle, mesh_verts, wm.md->indices,
                                                        opts);
                    };
                    auto draw_world_mesh = [&](const WorldMeshItem& wm) {
                        draw_world_mesh_to(wm, vw, vh);
                    };
                    // Render active Cameras with an assigned RenderTexture (targetTexture) into
                    // offscreen RGBA8 targets so downstream RawImage/Material consumers display them.
                    std::vector<WorldMeshItem> screen_world_meshes;
                    screen_world_meshes.reserve(world_meshes.size());
                    {
                        std::vector<CamInfo> rt_cams;
                        for (const auto& ci : active_cams) {
                            if (ci.cam && ci.cam->cam_target_texture &&
                                ci.cam->cam_target_texture->class_id == 84 &&
                                ci.cam->cam_target_texture->rt_width > 0 &&
                                ci.cam->cam_target_texture->rt_height > 0) {
                                rt_cams.push_back(ci);
                            }
                        }
                        std::stable_sort(rt_cams.begin(), rt_cams.end(),
                                         [](const CamInfo& a, const CamInfo& b) {
                                             return a.depth < b.depth;
                                         });
                        std::unordered_set<const proscenia::NativeAssetObject*> cleared_rts;
                        for (const auto& ci : rt_cams) {
                            const auto* rt = ci.cam->cam_target_texture;
                            const uint32_t rw = static_cast<uint32_t>(std::min(rt->rt_width, 4096));
                            const uint32_t rh =
                                static_cast<uint32_t>(std::min(rt->rt_height, 4096));
                            auto& slot = cam_rt_gpu[rt];
                            if (slot.handle == proscenia::kNullTextureHandle || slot.width != rw ||
                                slot.height != rh) {
                                if (slot.handle != proscenia::kNullTextureHandle) {
                                    metal.destroy_texture(slot.handle);
                                }
                                auto rtr = metal.create_render_target(rw, rh, false);
                                if (!rtr) {
                                    slot = CamRtEntry{};
                                    continue;
                                }
                                slot = CamRtEntry{rtr.value(), rw, rh};
                            }
                            const bool first_pass = cleared_rts.insert(rt).second;
                            const bool do_clear =
                                first_pass &&
                                (ci.cam->cam_clear_flags == 1 || ci.cam->cam_clear_flags == 2);
                            // Ensure textures used inside this RT pass are uploaded before
                            // switching the active Metal render encoder.
                            for (const auto& wm : world_meshes) {
                                if (wm.cam.cam == ci.cam) {
                                    if (!ensure_gpu_texture_obj(wm.tex, -1)) {
                                        (void)ensure_gpu_texture(wm.tex->file_key, wm.tex->path_id,
                                                                 -1);
                                    }
                                }
                            }
                            if (!metal.begin_render_target(slot.handle, do_clear,
                                                           ci.cam->cam_bg_color)) {
                                continue;
                            }
                            for (const auto& wm : world_meshes) {
                                if (wm.cam.cam == ci.cam) {
                                    draw_world_mesh_to(wm, static_cast<float>(rw),
                                                       static_cast<float>(rh));
                                }
                            }
                            metal.end_render_target();
                        }
                        for (auto& wm : world_meshes) {
                            if (!wm.cam.cam || !wm.cam.cam->cam_target_texture) {
                                screen_world_meshes.push_back(std::move(wm));
                            }
                        }
                        world_meshes = std::move(screen_world_meshes);
                    }
                    // World-space 2D SpriteRenderer pass (class_id == 212) projected through the
                    // highest-depth active orthographic Camera (default orthoSize=5.0).
                    {
                        float cam_x = 0.0f, cam_y = 0.0f, ortho_size = 5.0f;
                        bool found_cam = false;
                        float best_depth = -1e9f;
                        auto world_trs = [](const proscenia::NativeAssetObject* go, float& wx,
                                            float& wy, float& wz, float& sx, float& sy,
                                            float& rot_rad) {
                            wx = wy = wz = rot_rad = 0.0f;
                            sx = sy = 1.0f;
                            const auto* tr = go ? go->transform : nullptr;
                            int d = 0;
                            while (tr && d++ < 32) {
                                wx = wx * tr->local_scale.x + tr->local_position.x;
                                wy = wy * tr->local_scale.y + tr->local_position.y;
                                wz += tr->local_position.z;
                                sx *= tr->local_scale.x;
                                sy *= tr->local_scale.y;
                                rot_rad += quat_to_screen_rotation_rad(tr->local_rotation);
                                tr = tr->parent;
                            }
                        };
                        for (const auto& up : obj_bridge.objects()) {
                            const auto* c = up.get();
                            if (!c || c->class_id != 20 || !c->enabled || !c->owner_go ||
                                !c->owner_go->active_self || c->owner_go->is_prefab_template) {
                                continue;
                            }
                            if (!found_cam || c->cam_depth > best_depth) {
                                found_cam = true;
                                best_depth = c->cam_depth;
                                if (c->cam_ortho && c->cam_ortho_size > 0.01f) {
                                    ortho_size = c->cam_ortho_size;
                                }
                                float dummy_z = 0.0f, dsx = 1.0f, dsy = 1.0f, drot = 0.0f;
                                world_trs(c->owner_go, cam_x, cam_y, dummy_z, dsx, dsy, drot);
                            }
                        }
                        struct WorldSpriteItem {
                            const proscenia::NativeAssetObject* sr = nullptr;
                            float wx = 0.0f, wy = 0.0f, wz = 0.0f;
                            float sx = 1.0f, sy = 1.0f, rot = 0.0f;
                        };
                        std::vector<WorldSpriteItem> world_sprites;
                        for (const auto& up : obj_bridge.objects()) {
                            const auto* sr = up.get();
                            if (!sr || sr->class_id != 212 || !sr->renderer_enabled ||
                                !sr->owner_go || !sr->owner_go->active_self ||
                                sr->owner_go->is_prefab_template || !sr->sr_sprite ||
                                sr->sr_sprite->class_id != 213 || sr->sr_color.a <= 0.01f) {
                                continue;
                            }
                            WorldSpriteItem item{};
                            item.sr = sr;
                            world_trs(sr->owner_go, item.wx, item.wy, item.wz, item.sx, item.sy,
                                      item.rot);
                            world_sprites.push_back(item);
                        }
                        if (!world_sprites.empty()) {
                            std::stable_sort(world_sprites.begin(), world_sprites.end(),
                                             [](const WorldSpriteItem& a,
                                                const WorldSpriteItem& b) {
                                                 if (a.sr->sorting_layer_id !=
                                                     b.sr->sorting_layer_id) {
                                                     return a.sr->sorting_layer_id <
                                                            b.sr->sorting_layer_id;
                                                 }
                                                 if (a.sr->sorting_order != b.sr->sorting_order) {
                                                     return a.sr->sorting_order <
                                                            b.sr->sorting_order;
                                                 }
                                                 return a.wz > b.wz;
                                             });
                            const float px_per_unit = vh / (2.0f * ortho_size);
                            for (const auto& ws : world_sprites) {
                                const auto* sp = ws.sr->sr_sprite;
                                const auto* te = ensure_gpu_texture_obj(sp->sprite_texture, -1);
                                if (!te) {
                                    te = ensure_gpu_texture(sp->sprite_tex_file_key,
                                                            sp->sprite_tex_path_id, -1);
                                }
                                if (!te) continue;
                                const float ppu = sp->sprite_pixels_to_units > 0.0f
                                                      ? sp->sprite_pixels_to_units
                                                      : 100.0f;
                                const float sw_px =
                                    (sp->sprite_rect.width / ppu) * std::fabs(ws.sx) * px_per_unit;
                                const float sh_px =
                                    (sp->sprite_rect.height / ppu) * std::fabs(ws.sy) * px_per_unit;
                                const float cx = vw * 0.5f + (ws.wx - cam_x) * px_per_unit;
                                const float cy = vh * 0.5f - (ws.wy - cam_y) * px_per_unit;
                                const float qx = cx - sw_px * sp->sprite_pivot.x;
                                const float qy = cy - sh_px * (1.0f - sp->sprite_pivot.y);
                                proscenia::Rect uv = proscenia::sprite_rect_to_top_down_uv(
                                    sp->sprite_rect, te->width, te->height);
                                if (ws.sr->sr_flip_x || ws.sx < 0.0f) {
                                    uv.x += uv.width;
                                    uv.width = -uv.width;
                                }
                                if (ws.sr->sr_flip_y || ws.sy < 0.0f) {
                                    uv.y += uv.height;
                                    uv.height = -uv.height;
                                }
                                metal.draw_quad(proscenia::QuadDrawCmd{
                                    te->handle, proscenia::Rect{qx, qy, sw_px, sh_px}, uv,
                                    ws.sr->sr_color, ws.rot});
                            }
                        }
                    }

                    // Collect & sort active root Canvases by sortingOrder.
                    struct RootCanvas {
                        const proscenia::NativeAssetObject* go = nullptr;
                        float cam_depth = 0.0f;
                        int32_t sorting_layer_id = 0;
                        int32_t sorting_order = 0;
                        int32_t render_mode = 0;
                        float sort_depth = 0.0f;
                        bool is_loading = false;
                        float anc_alpha = 1.0f;
                        bool anc_interact = true;
                        bool anc_blocks = true;
                    };
                    std::vector<RootCanvas> root_canvases;
                    for (const auto& up : obj_bridge.objects()) {
                        const auto* go = up.get();
                        if (!go || go->class_id != 1 || !go->active_self || !go->transform ||
                            go->transform->class_id != 224) {
                            continue;
                        }
                        bool has_canvas = false;
                        float cam_depth = 0.0f;
                        int32_t sort_layer = 0;
                        int32_t sort_order = 0;
                        int32_t rmode = 0;
                        float sort_depth = 0.0f;
                        bool has_cg = false;
                        bool touched_visible = false;
                        for (const auto* c : go->components) {
                            if (!c) continue;
                            if (c->class_id == 223 && c->enabled) {
                                has_canvas = true;
                                sort_layer = c->canvas_sorting_layer_id;
                                sort_order = c->canvas_sorting_order;
                                rmode = c->canvas_render_mode;
                                if (c->canvas_world_camera) {
                                    cam_depth = c->canvas_world_camera->cam_depth;
                                } else if (rmode == 0) {
                                    cam_depth = 1.0e6f;
                                }
                                sort_depth = (rmode == 1) ? c->canvas_plane_distance
                                                          : go->transform->local_position.z;
                            }
                            if (c->class_id == 225 && c->enabled) {
                                has_cg = true;
                                if (c->canvas_alpha_touched && c->canvas_alpha > 0.01f) {
                                    touched_visible = true;
                                }
                            }
                        }
                        if (!has_canvas) continue;

                        // Walk ancestors for nested Canvases, inactive parents, and parent
                        // CanvasGroups (e.g. TimerUI[CanvasGroup alpha=0] -> Canvas -> Image).
                        bool ancestor_canvas = false;
                        bool ancestor_inactive = false;
                        bool self_ignores_parent = false;
                        for (const auto* c : go->components) {
                            if (c && c->class_id == 225 && c->enabled &&
                                c->canvas_ignore_parent_groups) {
                                self_ignores_parent = true;
                            }
                        }
                        float anc_alpha = 1.0f;
                        bool anc_interact = true;
                        bool anc_blocks = true;
                        bool anc_has_cg = false;
                        bool anc_touched_visible = false;
                        bool ignore_higher = self_ignores_parent;
                        for (const auto* p = go->transform->parent; p; p = p->parent) {
                            if (!p->owner_go) continue;
                            if (!p->owner_go->active_self) {
                                ancestor_inactive = true;
                                break;
                            }
                            for (const auto* c : p->owner_go->components) {
                                if (!c) continue;
                                if (c->class_id == 223 && c->enabled) {
                                    ancestor_canvas = true;
                                }
                                if (c->class_id == 225 && c->enabled && !ignore_higher) {
                                    anc_has_cg = true;
                                    anc_alpha = proscenia::combine_canvas_group_alpha(
                                        anc_alpha, c->canvas_alpha,
                                        c->canvas_ignore_parent_groups);
                                    anc_interact = c->canvas_ignore_parent_groups
                                                       ? c->canvas_interactable
                                                       : (anc_interact && c->canvas_interactable);
                                    anc_blocks = c->canvas_ignore_parent_groups
                                                     ? c->canvas_blocks_raycasts
                                                     : (anc_blocks && c->canvas_blocks_raycasts);
                                    if (c->canvas_alpha_touched && c->canvas_alpha > 0.01f) {
                                        anc_touched_visible = true;
                                    }
                                    if (c->canvas_ignore_parent_groups) {
                                        ignore_higher = true;
                                    }
                                }
                            }
                            if (ancestor_canvas) break;
                        }
                        if (ancestor_canvas || ancestor_inactive) continue;

                        const std::string low_name = to_lower_ascii(go->name_utf8);
                        const bool is_loading = (low_name.find("loading") != std::string::npos);
                        if (is_loading && (touched_visible || anc_touched_visible) &&
                            min_loading_ms > 0 && loading_hold_until_ms == 0) {
                            loading_hold_until_ms = total_ms + min_loading_ms;
                        }
                        const bool hold_loading =
                            is_loading && min_loading_ms > 0 && total_ms < loading_hold_until_ms;
                        const bool any_cg = has_cg || anc_has_cg;
                        const bool any_touched_visible =
                            (has_cg ? touched_visible : true) &&
                            (anc_has_cg ? anc_touched_visible : true) &&
                            (touched_visible || anc_touched_visible);
                        const bool plain_scene_canvas = !any_cg && !go->is_prefab_template;
                        if (!any_touched_visible && !hold_loading && !plain_scene_canvas) {
                            continue;
                        }
                        if (anc_alpha <= 0.01f && !hold_loading) continue;
                        root_canvases.push_back(RootCanvas{
                            go, cam_depth, sort_layer, sort_order, rmode, sort_depth, is_loading,
                            hold_loading ? 1.0f : anc_alpha, anc_interact, anc_blocks});
                    }
                    std::stable_sort(root_canvases.begin(), root_canvases.end(),
                                     [](const RootCanvas& a, const RootCanvas& b) {
                                         if (std::fabs(a.cam_depth - b.cam_depth) > 1e-4f) {
                                             return a.cam_depth < b.cam_depth;
                                         }
                                         if (a.sorting_layer_id != b.sorting_layer_id) {
                                             return a.sorting_layer_id < b.sorting_layer_id;
                                         }
                                         if (a.sorting_order != b.sorting_order) {
                                             return a.sorting_order < b.sorting_order;
                                         }
                                         if (std::fabs(a.sort_depth - b.sort_depth) > 0.01f) {
                                             return a.sort_depth > b.sort_depth;
                                         }
                                         return false;
                                     });

                    std::vector<proscenia::UiQuadItem> ui_quads;
                    std::vector<proscenia::Rect> scissor_stack;
                    size_t ui_quad_total = 0;
                    size_t ui_text_count = 0;
                    size_t ui_button_count = 0;
                    size_t ui_nine_slice_count = 0;
                    const proscenia::Rect root_rect{0.0f, 0.0f, vw, vh};
                    float ui_scale = vh / 1080.0f;

                    auto current_scissor = [&]() -> const proscenia::Rect& {
                        return scissor_stack.empty() ? root_rect : scissor_stack.back();
                    };
                    auto flush_ui_quads = [&]() {
                        if (!ui_quads.empty()) {
                            ui_quad_total += ui_quads.size();
                            proscenia::submit_ui_quads(metal, ui_quads);
                            ui_quads.clear();
                        }
                    };

                    auto compute_rect_scaled = [&](const proscenia::NativeAssetObject* tr,
                                                   const proscenia::Rect& parent_rect, float sx,
                                                   float sy) -> proscenia::Rect {
                        proscenia::UiRectInput ri{};
                        ri.anchor_min = tr->anchor_min;
                        ri.anchor_max = tr->anchor_max;
                        ri.anchored_position = {tr->anchored_position.x * sx,
                                                tr->anchored_position.y * sy};
                        ri.size_delta = {tr->size_delta.x * sx, tr->size_delta.y * sy};
                        ri.pivot = tr->pivot;
                        return proscenia::solve_rect_transform(parent_rect, ri);
                    };
                    auto compute_rect = [&](const proscenia::NativeAssetObject* tr,
                                            const proscenia::Rect& parent_rect) -> proscenia::Rect {
                        return compute_rect_scaled(tr, parent_rect, ui_scale, ui_scale);
                    };

                    auto get_layout_elem = [](const proscenia::NativeAssetObject* go)
                        -> proscenia::LayoutElementSpec {
                        proscenia::LayoutElementSpec out{};
                        if (!go) return out;
                        for (const auto* c : go->components) {
                            if (c && c->enabled && c->layout_elem.has_element) {
                                return c->layout_elem;
                            }
                        }
                        return out;
                    };

                    auto measure_cached_text = [&](const std::string& raw_text, float px_size,
                                                   float max_w,
                                                   const proscenia::NativeAssetObject* font_nat =
                                                       nullptr) -> proscenia::Vec2 {
                        const std::string clean = strip_rich_text_tags(raw_text);
                        if (clean.empty()) return proscenia::Vec2{0.0f, 0.0f};
                        const std::string font_name = font_nat ? font_nat->name_utf8 : std::string{};
                        const std::string norm_font = normalize_font_key(font_name);
                        const bool has_ttf =
                            !norm_font.empty() && font_registry.by_key.contains(norm_font);
                        const TmpSdfFont* sdf = has_ttf ? nullptr : get_tmp_sdf_font(font_nat);
                        const uint32_t bpx =
                            static_cast<uint32_t>(std::clamp(std::round(px_size), 10.0f, 160.0f));
                        const uint32_t bmw =
                            (max_w > 16.0f) ? ((static_cast<uint32_t>(max_w) + 31u) & ~31u) : 0u;
                        const std::string key =
                            (sdf ? ("sdf:" + sdf->name) : ("ct:" + norm_font)) + ":" +
                            std::to_string(bpx) + ":" + std::to_string(bmw) + ":" + clean;
                        if (auto it = text_size_cache.find(key); it != text_size_cache.end()) {
                            return it->second;
                        }
                        if (text_size_cache.size() > 512u) text_size_cache.clear();
                        proscenia::Vec2 measured{};
                        if (!sdf || !sdf->measure(clean, static_cast<float>(bpx),
                                                  static_cast<float>(bmw), measured)) {
                            measured = measure_text_size_ct(clean, static_cast<float>(bpx),
                                                            static_cast<float>(bmw),
                                                            &font_registry, font_name);
                        }
                        text_size_cache.emplace(key, measured);
                        return measured;
                    };

                    // Pass 1: bottom-up preferred sizing (LayoutElement -> LayoutGroup -> Text ->
                    // non-stretched RectTransform -> children max), memoized per Canvas scale.
                    std::unordered_map<const proscenia::NativeAssetObject*, proscenia::Vec2> pref_memo;
                    auto measure_preferred = [&](auto&& fn, const proscenia::NativeAssetObject* go,
                                                 const proscenia::Rect& fallback_rect,
                                                 int depth,
                                                 bool allow_child_fallback = true) -> proscenia::Vec2 {
                        if (!go || !go->active_self || depth > 20 || !go->transform ||
                            go->transform->class_id != 224) {
                            return proscenia::Vec2{0.0f, 0.0f};
                        }
                        if (allow_child_fallback) {
                            if (auto it = pref_memo.find(go); it != pref_memo.end()) {
                                return it->second;
                            }
                        }
                        const auto* tr = go->transform;
                        const proscenia::LayoutElementSpec le = get_layout_elem(go);
                        const proscenia::LayoutGroupSpec* lg = nullptr;
                        const proscenia::NativeAssetObject* txt_comp = nullptr;
                        for (const auto* c : go->components) {
                            if (!c || !c->enabled) continue;
                            if (c->layout_group.kind != proscenia::LayoutGroupKind::None) {
                                lg = &c->layout_group;
                            }
                            if (c->ui_has_text && !txt_comp) txt_comp = c;
                        }
                        const bool stretched_x = std::fabs(tr->anchor_max.x - tr->anchor_min.x) > 1e-4f;
                        const bool stretched_y = std::fabs(tr->anchor_max.y - tr->anchor_min.y) > 1e-4f;
                        const proscenia::Rect nat = compute_rect(tr, fallback_rect);

                        float pw = 0.0f;
                        float ph = 0.0f;
                        if (lg) {
                            std::vector<proscenia::Vec2> c_sizes;
                            for (const auto* ch_tr : tr->children) {
                                if (!ch_tr || !ch_tr->owner_go || !ch_tr->owner_go->active_self ||
                                    ch_tr->class_id != 224) {
                                    continue;
                                }
                                if (get_layout_elem(ch_tr->owner_go).ignore_layout) continue;
                                c_sizes.push_back(fn(fn, ch_tr->owner_go, fallback_rect, depth + 1));
                            }
                            const float pl = lg->padding_left * ui_scale;
                            const float pr = lg->padding_right * ui_scale;
                            const float pt = lg->padding_top * ui_scale;
                            const float pb = lg->padding_bottom * ui_scale;
                            const float sp = lg->spacing * ui_scale;
                            if (lg->kind == proscenia::LayoutGroupKind::Vertical) {
                                float max_w = 0.0f, sum_h = 0.0f;
                                for (const auto& cs : c_sizes) {
                                    max_w = std::max(max_w, cs.x);
                                    sum_h += cs.y;
                                }
                                const float gaps = c_sizes.size() > 1u
                                                       ? sp * static_cast<float>(c_sizes.size() - 1u)
                                                       : 0.0f;
                                pw = pl + pr + max_w;
                                ph = pt + pb + sum_h + gaps;
                            } else if (lg->kind == proscenia::LayoutGroupKind::Horizontal) {
                                float sum_w = 0.0f, max_h = 0.0f;
                                for (const auto& cs : c_sizes) {
                                    sum_w += cs.x;
                                    max_h = std::max(max_h, cs.y);
                                }
                                const float gaps = c_sizes.size() > 1u
                                                       ? sp * static_cast<float>(c_sizes.size() - 1u)
                                                       : 0.0f;
                                pw = pl + pr + sum_w + gaps;
                                ph = pt + pb + max_h;
                            } else if (lg->kind == proscenia::LayoutGroupKind::Grid) {
                                const float cw = std::max(1.0f, lg->cell_size.x * ui_scale);
                                const float ch = std::max(1.0f, lg->cell_size.y * ui_scale);
                                const float sx = lg->grid_spacing.x * ui_scale;
                                const float sy = lg->grid_spacing.y * ui_scale;
                                const size_t n = c_sizes.size();
                                size_t cols = 1;
                                if (n > 0) {
                                    if (lg->constraint == 1 && lg->constraint_count > 0) {
                                        cols = static_cast<size_t>(lg->constraint_count);
                                    } else if (lg->constraint == 2 && lg->constraint_count > 0) {
                                        const size_t rows = static_cast<size_t>(lg->constraint_count);
                                        cols = (n + rows - 1u) / rows;
                                    } else {
                                        const float avail_w =
                                            std::max(cw, fallback_rect.width - pl - pr);
                                        cols = static_cast<size_t>(std::max(
                                            1.0f, std::floor((avail_w + sx) / (cw + sx))));
                                    }
                                    const size_t rows = (n + cols - 1u) / cols;
                                    pw = pl + pr + static_cast<float>(cols) * cw +
                                         static_cast<float>(cols - 1u) * sx;
                                    ph = pt + pb + static_cast<float>(rows) * ch +
                                         static_cast<float>(rows - 1u) * sy;
                                } else {
                                    pw = pl + pr;
                                    ph = pt + pb;
                                }
                            }
                        } else if (txt_comp) {
                            const std::string live = obj_bridge.read_live_ui_text(host, *txt_comp);
                            const float live_fs =
                                obj_bridge.read_live_ui_font_size(host, *txt_comp);
                            const float max_tw =
                                (!stretched_x && tr->size_delta.x > 16.0f)
                                    ? (tr->size_delta.x * ui_scale)
                                    : (fallback_rect.width > 32.0f ? fallback_rect.width : 0.0f);
                            const proscenia::Vec2 tsz =
                                measure_cached_text(live, live_fs * ui_scale, max_tw,
                                                    obj_bridge.read_live_ui_font(host, *txt_comp));
                            pw = (!stretched_x && tr->size_delta.x > 1.0f)
                                     ? std::max(nat.width, tsz.x)
                                     : tsz.x;
                            ph = (!stretched_y && tr->size_delta.y > 1.0f)
                                     ? std::max(nat.height, tsz.y)
                                     : tsz.y;
                        } else if (allow_child_fallback) {
                            float max_cw = 0.0f, max_ch = 0.0f;
                            bool has_child = false;
                            for (const auto* ch_tr : tr->children) {
                                if (!ch_tr || !ch_tr->owner_go || !ch_tr->owner_go->active_self ||
                                    ch_tr->class_id != 224) {
                                    continue;
                                }
                                has_child = true;
                                const proscenia::Vec2 cs =
                                    fn(fn, ch_tr->owner_go, fallback_rect, depth + 1, true);
                                max_cw = std::max(max_cw, cs.x);
                                max_ch = std::max(max_ch, cs.y);
                            }
                            pw = (!stretched_x && tr->size_delta.x > 1.0f) ? nat.width
                                 : (tr->size_delta.x > 1.0f ? tr->size_delta.x * ui_scale : 0.0f);
                            ph = (!stretched_y && tr->size_delta.y > 1.0f) ? nat.height
                                 : (tr->size_delta.y > 1.0f ? tr->size_delta.y * ui_scale : 0.0f);
                            // Never leak parent fallback_rect back as preferred size for a
                            // full-stretch leaf graphic (e.g. Button background Image / Trigger).
                            if (pw < 1.0f && has_child) pw = max_cw;
                            if (ph < 1.0f && has_child) ph = max_ch;
                        }

                        if (le.has_element) {
                            if (le.preferred_width >= 0.0f) pw = le.preferred_width * ui_scale;
                            if (le.preferred_height >= 0.0f) ph = le.preferred_height * ui_scale;
                            if (le.min_width >= 0.0f) pw = std::max(pw, le.min_width * ui_scale);
                            if (le.min_height >= 0.0f) ph = std::max(ph, le.min_height * ui_scale);
                        }
                        const proscenia::Vec2 result{std::max(0.0f, pw), std::max(0.0f, ph)};
                        if (allow_child_fallback) {
                            pref_memo.emplace(go, result);
                        }
                        return result;
                    };

                    struct DeferredOverlayCanvas {
                        const proscenia::NativeAssetObject* go = nullptr;
                        proscenia::Rect rect;
                        int32_t sorting_order = 0;
                        float alpha = 1.0f;
                        bool interact = true;
                        bool blocks = true;
                        float rot = 0.0f;
                        float scale_x = 1.0f;
                        float scale_y = 1.0f;
                    };
                    std::vector<DeferredOverlayCanvas> deferred_overlays;
                    size_t canvas_hits_start = 0;
                    auto has_raycast_graphic_for_handler =
                        [](auto&& self, const proscenia::NativeAssetObject* node, int d) -> bool {
                        if (!node || !node->active_self || d > 2) return false;
                        bool has_c = false;
                        for (const auto* c : node->components) {
                            if (!c || !c->enabled) continue;
                            if (c->class_id == 223) has_c = true;
                            if (d > 0 && (c->is_button || c->is_toggle || c->is_dropdown ||
                                          c->is_slider || c->is_pointer_handler)) {
                                return false;
                            }
                        }
                        if (has_c) return false;
                        for (const auto* c : node->components) {
                            if (c && c->enabled && c->ui_has_graphic && c->ui_raycast_target) {
                                return true;
                            }
                        }
                        if (!node->transform) return false;
                        for (const auto* ch : node->transform->children) {
                            if (!ch || !ch->owner_go || ch->class_id != 224) continue;
                            if (std::fabs(ch->local_scale.x) < 1e-4f ||
                                std::fabs(ch->local_scale.y) < 1e-4f) {
                                continue;
                            }
                            if (self(self, ch->owner_go, d + 1)) return true;
                        }
                        return false;
                    };
                    const bool dump_diag_go = !diag_go_name.empty() && frame_idx == 25;
                    auto walk_ui = [&](auto&& fn, const proscenia::NativeAssetObject* go,
                                       const proscenia::Rect& parent_rect, float parent_alpha,
                                       bool parent_interactable, bool parent_blocks,
                                       const proscenia::Rect* override_rect, float accum_rot,
                                       int depth, bool dump_tree,
                                       bool inside_interactive,
                                       bool allow_override_canvas,
                                       float parent_sx, float parent_sy) -> void {
                        if (!go || !go->active_self || depth > 24) return;
                        const proscenia::NativeAssetObject* tr = go->transform;
                        if (!tr || tr->class_id != 224) return;
                        // Root ScreenSpace Canvas prefabs commonly serialize localScale=(0,0,0)
                        // because Unity drives Canvas scale from CanvasScaler at runtime.
                        if (depth > 0 && (std::fabs(tr->local_scale.x) < 1e-4f ||
                                          std::fabs(tr->local_scale.y) < 1e-4f)) {
                            return;
                        }

                        // Defer nested overrideSorting Canvases (e.g. Dropdown List, popup modals)
                        // so they render and hit-test above sibling controls like ReturnButton.
                        if (depth > 0 && !dump_tree && !allow_override_canvas) {
                            for (const auto* comp : go->components) {
                                if (comp && comp->class_id == 223 && comp->enabled &&
                                    comp->canvas_override_sorting) {
                                    const proscenia::Rect ov_rect =
                                        override_rect ? *override_rect
                                                      : compute_rect_scaled(tr, parent_rect,
                                                                            parent_sx, parent_sy);
                                    deferred_overlays.push_back(DeferredOverlayCanvas{
                                        go, ov_rect, comp->canvas_sorting_order, parent_alpha,
                                        parent_interactable, parent_blocks, accum_rot, parent_sx,
                                        parent_sy});
                                    return;
                                }
                            }
                        }

                        float eff_alpha = parent_alpha;
                        bool eff_interact = parent_interactable;
                        bool eff_blocks = parent_blocks;
                        bool has_mask = false;
                        bool show_mask_graphic = true;
                        bool has_rect_mask_2d = false;
                        bool go_has_button = false;
                        bool go_has_canvas = false;
                        bool cr_cull = false;
                        float cr_alpha = 1.0f;
                        proscenia::Color cr_color{1.0f, 1.0f, 1.0f, 1.0f};
                        const proscenia::LayoutGroupSpec* active_layout = nullptr;
                        int32_t fit_h = 0, fit_v = 0;

                        for (const auto* comp : go->components) {
                            if (!comp || !comp->enabled) continue;
                            if (comp->class_id == 223) go_has_canvas = true;
                            if (comp->class_id == 222) {
                                cr_cull = comp->cr_cull;
                                cr_alpha = comp->cr_alpha;
                                cr_color = comp->cr_color;
                            }
                            if (comp->class_id == 225) {
                                eff_alpha = proscenia::combine_canvas_group_alpha(
                                    eff_alpha, comp->canvas_alpha,
                                    comp->canvas_ignore_parent_groups);
                                eff_interact = comp->canvas_ignore_parent_groups
                                                   ? comp->canvas_interactable
                                                   : (eff_interact && comp->canvas_interactable);
                                eff_blocks = comp->canvas_ignore_parent_groups
                                                 ? comp->canvas_blocks_raycasts
                                                 : (eff_blocks && comp->canvas_blocks_raycasts);
                            }
                            if (comp->ui_has_mask) {
                                has_mask = true;
                                show_mask_graphic = show_mask_graphic && comp->ui_show_mask_graphic;
                            }
                            if (comp->ui_has_rect_mask_2d) has_rect_mask_2d = true;
                            if (comp->content_fit_h != 0) fit_h = comp->content_fit_h;
                            if (comp->content_fit_v != 0) fit_v = comp->content_fit_v;
                            if (comp->layout_group.kind != proscenia::LayoutGroupKind::None) {
                                active_layout = &comp->layout_group;
                            }
                            if (comp->is_button || comp->is_toggle || comp->is_dropdown ||
                                comp->is_slider || comp->is_pointer_handler) {
                                go_has_button = true;
                            }
                        }
                        if (eff_alpha <= 0.01f && !dump_tree) return;

                        proscenia::Rect rect =
                            override_rect
                                ? *override_rect
                                : compute_rect_scaled(tr, parent_rect, parent_sx, parent_sy);
                        // Apply ContentSizeFitter (or zero-sized LayoutGroup fallback) around pivot.
                        // In Unity UGUI, ContentSizeFitter queries enabled ILayoutElements on the
                        // same GameObject only (never recursing into children without a LayoutGroup).
                        if (active_layout || fit_h != 0 || fit_v != 0) {
                            const proscenia::Vec2 pref =
                                measure_preferred(measure_preferred, go, parent_rect, depth,
                                                  /*allow_child_fallback=*/false);
                            if ((fit_h != 0 || (active_layout && rect.width < 1.0f)) &&
                                pref.x > 0.5f) {
                                const float dw = pref.x - rect.width;
                                rect.x -= dw * tr->pivot.x;
                                rect.width = pref.x;
                            }
                            if ((fit_v != 0 || (active_layout && rect.height < 1.0f)) &&
                                pref.y > 0.5f) {
                                const float dh = pref.y - rect.height;
                                rect.y -= dh * (1.0f - tr->pivot.y);
                                rect.height = pref.y;
                            }
                        }
                        // Honor non-unit localScale around RectTransform.pivot and propagate to
                        // children so child RectTransform sizeDelta/anchoredPosition stay in
                        // parent local units.
                        float eff_sx = parent_sx;
                        float eff_sy = parent_sy;
                        if (depth > 0 && (std::fabs(tr->local_scale.x - 1.0f) > 1e-3f ||
                                          std::fabs(tr->local_scale.y - 1.0f) > 1e-3f)) {
                            const float sx = std::fabs(tr->local_scale.x);
                            const float sy = std::fabs(tr->local_scale.y);
                            const float px = rect.x + rect.width * tr->pivot.x;
                            const float py = rect.y + rect.height * (1.0f - tr->pivot.y);
                            rect.width *= sx;
                            rect.height *= sy;
                            rect.x = px - rect.width * tr->pivot.x;
                            rect.y = py - rect.height * (1.0f - tr->pivot.y);
                            eff_sx *= sx;
                            eff_sy *= sy;
                        }

                        const float eff_rot =
                            accum_rot + quat_to_screen_rotation_rad(tr->local_rotation);

                        if (dump_tree && depth <= 9) {
                            std::string indent(static_cast<size_t>(depth * 2), ' ');
                            std::string info;
                            const auto le = get_layout_elem(go);
                            if (le.has_element) {
                                info += " [LE ign=" + std::to_string(le.ignore_layout ? 1 : 0) +
                                        " p=" + std::to_string(static_cast<int>(le.preferred_width)) +
                                        "x" + std::to_string(static_cast<int>(le.preferred_height)) +
                                        " f=" + std::to_string(le.flexible_width) + "," +
                                        std::to_string(le.flexible_height) + "]";
                            }
                            if (fit_h || fit_v) {
                                info += " [CSF " + std::to_string(fit_h) + "," +
                                        std::to_string(fit_v) + "]";
                            }
                            if (has_mask) {
                                info += " [Mask show=" + std::to_string(show_mask_graphic ? 1 : 0) +
                                        "]";
                            }
                            if (has_rect_mask_2d) info += " [RM2D]";
                            for (const auto* c : go->components) {
                                if (!c) continue;
                                if (c->class_id == 223) info += " [Canvas]";
                                if (c->class_id == 225) {
                                    info += " [CG a=" + std::to_string(c->canvas_alpha) +
                                            " t=" + (c->canvas_alpha_touched ? "1" : "0") + "]";
                                }
                                if (c->ui_has_graphic) {
                                    info += " [Img t=" + std::to_string(c->ui_image_type) +
                                            " pa=" + (c->ui_preserve_aspect ? "1" : "0") +
                                            " rt=" + (c->ui_raycast_target ? "1" : "0") +
                                            " a=" + std::to_string(c->ui_color.a) + "]";
                                }
                                if (c->layout_group.kind != proscenia::LayoutGroupKind::None) {
                                    info += " [LG k=" +
                                            std::to_string(
                                                static_cast<int>(c->layout_group.kind)) +
                                            " cw=" + (c->layout_group.control_width ? "1" : "0") +
                                            " ch=" + (c->layout_group.control_height ? "1" : "0") +
                                            " ew=" +
                                            (c->layout_group.force_expand_width ? "1" : "0") +
                                            " eh=" +
                                            (c->layout_group.force_expand_height ? "1" : "0") + "]";
                                }
                                if (c->is_button) info += " [Btn]";
                                if (c->is_toggle) info += " [Tgl]";
                                if (c->is_dropdown) info += " [Drp]";
                                if (c->ui_has_text) {
                                    info += " [Txt=\"" + c->ui_text + "\"]";
                                }
                            }
                            std::printf("[GO-DUMP] %s\"%s\" r=(%.0f,%.0f,%.0f,%.0f) "
                                        "sd=(%.0f,%.0f)%s\n",
                                        indent.c_str(), go->name_utf8.c_str(), rect.x, rect.y,
                                        rect.width, rect.height, tr->size_delta.x, tr->size_delta.y,
                                        info.c_str());
                        }

                        const bool push_scissor = (has_mask || has_rect_mask_2d) && !dump_tree;
                        if (push_scissor) {
                            const proscenia::Rect clipped = intersect_rect(current_scissor(), rect);
                            if (clipped.width < 1.0f || clipped.height < 1.0f) return;
                            flush_ui_quads();
                            scissor_stack.push_back(clipped);
                            metal.set_scissor_rect(&clipped);
                        }

                        const bool next_inside_interactive = inside_interactive || go_has_button;
                        if (!dump_tree) {
                            const proscenia::Rect hit_rect = intersect_rect(current_scissor(), rect);
                            // Push non-button Graphic blockers only outside interactive controls so
                            // child Images inside Buttons/Toggles/Dropdowns bubble clicks cleanly
                            // while opaque modal panels block clicks behind.
                            if (!next_inside_interactive && !cr_cull && cr_alpha > 0.01f &&
                                eff_blocks && hit_rect.width > 1.0f && hit_rect.height > 1.0f) {
                                for (const auto* comp : go->components) {
                                    if (!comp || !comp->enabled || !comp->ui_has_graphic ||
                                        !comp->ui_raycast_target) {
                                        continue;
                                    }
                                    if (has_mask && !show_mask_graphic) continue;
                                    const proscenia::Color hit_col =
                                        obj_bridge.read_live_ui_color(host, *comp, false, false);
                                    if (hit_col.a * cr_color.a * cr_alpha * eff_alpha > 0.05f) {
                                        ui_hits.push_back(UiHitEntry{nullptr, false, false, 0,
                                                                     hit_rect, hit_rect,
                                                                     go->name_utf8});
                                        break;
                                    }
                                }
                            }

                            for (const auto* comp : go->components) {
                                if (!comp || !comp->enabled) continue;
                                if (comp->is_slider && eff_interact && eff_blocks) {
                                    proscenia::Rect track = rect;
                                    proscenia::Rect s_hit = rect;
                                    if (const auto* handle_tr =
                                            obj_bridge.get_slider_handle_transform(host, *comp)) {
                                        const auto* cont = handle_tr->parent;
                                        if (cont && cont != tr) {
                                            std::vector<const proscenia::NativeAssetObject*> chain;
                                            const auto* cur = cont;
                                            for (int g = 0; cur && cur != tr && g < 8; ++g) {
                                                chain.push_back(cur);
                                                cur = cur->parent;
                                            }
                                            if (cur == tr) {
                                                proscenia::Rect cr = rect;
                                                float csx = eff_sx, csy = eff_sy;
                                                for (auto ci = chain.rbegin(); ci != chain.rend();
                                                     ++ci) {
                                                    cr = compute_rect_scaled(*ci, cr, csx, csy);
                                                    csx *= std::fabs((*ci)->local_scale.x);
                                                    csy *= std::fabs((*ci)->local_scale.y);
                                                }
                                                track = cr;
                                                const float hh = std::max(
                                                    {track.height,
                                                     std::fabs(handle_tr->size_delta.y) * csy *
                                                         std::fabs(handle_tr->local_scale.y),
                                                     40.0f * ui_scale});
                                                const float pad = 16.0f * ui_scale;
                                                s_hit = proscenia::Rect{
                                                    track.x - pad,
                                                    track.y + track.height * 0.5f - hh * 0.5f,
                                                    track.width + pad * 2.0f, hh};
                                            }
                                        }
                                    }
                                    s_hit = intersect_rect(current_scissor(), s_hit);
                                    if (s_hit.width > 1.0f && s_hit.height > 1.0f) {
                                        const int32_t sdir =
                                            obj_bridge.get_slider_direction(host, *comp);
                                        ui_hits.push_back(UiHitEntry{comp, false, true, sdir,
                                                                     s_hit, track, go->name_utf8});
                                        ++ui_button_count;
                                    }
                                } else if ((comp->is_button || comp->is_toggle ||
                                            comp->is_dropdown) &&
                                           eff_interact && eff_blocks && hit_rect.width > 1.0f &&
                                           hit_rect.height > 1.0f) {
                                    ui_hits.push_back(UiHitEntry{comp, false, false, 0, hit_rect,
                                                                 hit_rect, go->name_utf8});
                                    ++ui_button_count;
                                } else if (comp->is_pointer_handler && eff_interact && eff_blocks &&
                                           hit_rect.width > 1.0f && hit_rect.height > 1.0f) {
                                    // Unity UGUI GraphicRaycaster skips non-Graphic handlers:
                                    // Canvas roots never steal clicks, and background catch-all
                                    // receivers (e.g. UguiBackgroundRaycastReciever) sit at the
                                    // bottom of their Canvas below foreground buttons.
                                    if (has_raycast_graphic_for_handler(
                                            has_raycast_graphic_for_handler, go, 0)) {
                                        ui_hits.push_back(UiHitEntry{comp, true, false, 0, hit_rect,
                                                                     hit_rect, go->name_utf8});
                                    } else if (!go_has_canvas) {
                                        const auto ins =
                                            ui_hits.begin() +
                                            static_cast<std::ptrdiff_t>(
                                                std::min(canvas_hits_start, ui_hits.size()));
                                        ui_hits.insert(ins, UiHitEntry{comp, true, false, 0,
                                                                       hit_rect, hit_rect,
                                                                       go->name_utf8});
                                    }
                                }
                                if (!cr_cull && cr_alpha > 0.01f && comp->ui_has_graphic &&
                                    !(has_mask && !show_mask_graphic)) {
                                    proscenia::Color live_col =
                                        obj_bridge.read_live_ui_color(host, *comp, false, false);
                                    const proscenia::NativeAssetObject* raw_live_tex = nullptr;
                                    if (comp->ui_is_raw_image) {
                                        raw_live_tex = obj_bridge.read_live_ui_texture(host, *comp);
                                        // Custom post-process UI materials on a RenderTexture
                                        // RawImage (e.g. exposure/whiteout shaders) commonly pack
                                        // non-RGB parameters into Graphic.m_Color; without custom
                                        // shader execution, multiplying directly would tint the
                                        // entire camera feed.
                                        if (raw_live_tex && raw_live_tex->class_id == 84 &&
                                            host->vtable->resolve_handle &&
                                            host->vtable->get_field_ptr) {
                                            proscenia_vm_object_t ro = PROSCENIA_VM_HANDLE_NULL;
                                            void* mp = nullptr;
                                            if (host->vtable->resolve_handle(host, comp->gc_handle,
                                                                             &ro) ==
                                                    PROSCENIA_SCRIPT_OK &&
                                                ro &&
                                                host->vtable->get_field_ptr(host, ro, "m_Material",
                                                                            &mp) ==
                                                    PROSCENIA_SCRIPT_OK &&
                                                mp) {
                                                live_col.r = 1.0f;
                                                live_col.g = 1.0f;
                                                live_col.b = 1.0f;
                                            }
                                        }
                                    }
                                    const proscenia::Color draw_col{
                                        std::clamp(live_col.r * cr_color.r, 0.0f, 1.0f),
                                        std::clamp(live_col.g * cr_color.g, 0.0f, 1.0f),
                                        std::clamp(live_col.b * cr_color.b, 0.0f, 1.0f),
                                        std::clamp(live_col.a * cr_color.a, 0.0f, 1.0f) * cr_alpha,
                                    };
                                    if (draw_col.a <= 0.01f) continue;
                                    proscenia::TextureHandle th = proscenia::kNullTextureHandle;
                                    proscenia::Rect uv{0.0f, 0.0f, 1.0f, 1.0f};
                                    proscenia::Rect draw_rect = rect;
                                    const proscenia::NativeAssetObject* sp = nullptr;
                                    uint32_t tex_w = 0, tex_h = 0;
                                    if (!comp->ui_is_raw_image) {
                                        const auto* live_sp =
                                            obj_bridge.read_live_ui_sprite(host, *comp);
                                        if (live_sp && live_sp->class_id == 213) {
                                            sp = live_sp;
                                            const auto* te =
                                                ensure_gpu_texture_obj(sp->sprite_texture, -1);
                                            if (!te) {
                                                te = ensure_gpu_texture(
                                                    sp->sprite_tex_file_key,
                                                    sp->sprite_tex_path_id, -1);
                                            }
                                            if (te) {
                                                th = te->handle;
                                                tex_w = te->width;
                                                tex_h = te->height;
                                                uv = proscenia::sprite_rect_to_top_down_uv(
                                                    sp->sprite_rect, te->width, te->height);
                                            }
                                        }
                                    } else {
                                        const auto* live_tex = raw_live_tex
                                                                   ? raw_live_tex
                                                                   : obj_bridge.read_live_ui_texture(
                                                                         host, *comp);
                                        if (live_tex && (live_tex->class_id == 28 ||
                                                         live_tex->class_id == 84)) {
                                            const auto* te = ensure_gpu_texture_obj(live_tex, -1);
                                            if (!te) {
                                                te = ensure_gpu_texture(
                                                    live_tex->file_key, live_tex->path_id, -1);
                                            }
                                            if (te) {
                                                th = te->handle;
                                                tex_w = te->width;
                                                tex_h = te->height;
                                                uv = obj_bridge.read_live_ui_uv_rect(host, *comp);
                                            }
                                        }
                                    }
                                    if (th != proscenia::kNullTextureHandle) {
                                        proscenia::Vec2 st_scale{1.0f, 1.0f};
                                        proscenia::Vec2 st_offset{0.0f, 0.0f};
                                        if (obj_bridge.read_live_ui_material_st(
                                                host, *comp, st_scale, st_offset)) {
                                            const float v_bu_min =
                                                1.0f - (uv.y + uv.height) +
                                                uv.height * st_offset.y;
                                            const float new_h = uv.height * st_scale.y;
                                            uv.x = uv.x + uv.width * st_offset.x;
                                            uv.width = uv.width * st_scale.x;
                                            uv.y = 1.0f - (v_bu_min + new_h);
                                            uv.height = new_h;
                                        }
                                    }
                                    // Unity Image and RawImage render a solid m_Color quad (using
                                    // the 1x1 white fallback texture) when no Sprite/Texture is
                                    // assigned or a tiny built-in white sprite is used.
                                    if (draw_rect.width > 0.5f && draw_rect.height > 0.5f) {
                                        if (th != proscenia::kNullTextureHandle &&
                                            comp->ui_preserve_aspect && sp &&
                                            sp->sprite_rect.width > 0.5f &&
                                            sp->sprite_rect.height > 0.5f) {
                                            const float sa =
                                                sp->sprite_rect.width / sp->sprite_rect.height;
                                            const float da = draw_rect.width / draw_rect.height;
                                            if (sa > da) {
                                                const float nh = draw_rect.width / sa;
                                                draw_rect.y += (draw_rect.height - nh) * 0.5f;
                                                draw_rect.height = nh;
                                            } else {
                                                const float nw = draw_rect.height * sa;
                                                draw_rect.x += (draw_rect.width - nw) * 0.5f;
                                                draw_rect.width = nw;
                                            }
                                        }
                                        if (diag_ui && frame_idx == 25) {
                                            std::string root_nm =
                                                (go->transform && go->transform->parent &&
                                                 go->transform->parent->owner_go)
                                                    ? go->transform->parent->owner_go->name_utf8
                                                    : "";
                                            std::printf("[UI-DRAW] go=\"%s\" p=\"%s\" "
                                                        "rect=(%.0f,%.0f,%.0f,%.0f) "
                                                        "type=%d tex=%llu col=(%.2f,%.2f,%.2f) "
                                                        "alpha=%.2f cr_a=%.2f cr_ca=%.2f\n",
                                                        go->name_utf8.c_str(), root_nm.c_str(),
                                                        draw_rect.x, draw_rect.y, draw_rect.width,
                                                        draw_rect.height, comp->ui_image_type,
                                                        static_cast<unsigned long long>(th),
                                                        draw_col.r, draw_col.g, draw_col.b,
                                                        eff_alpha * draw_col.a, cr_alpha,
                                                        cr_color.a);
                                        }
                                        if (th != proscenia::kNullTextureHandle &&
                                            !comp->ui_is_raw_image && comp->ui_image_type == 1 &&
                                            sp) {
                                            const size_t before = ui_quads.size();
                                            proscenia::append_nine_slice_quads(
                                                ui_quads, th, draw_rect, sp->sprite_rect,
                                                sp->sprite_border, tex_w, tex_h, ui_scale,
                                                draw_col, eff_alpha, eff_rot);
                                            if (ui_quads.size() > before + 1u) {
                                                ++ui_nine_slice_count;
                                            }
                                        } else {
                                            if (!comp->ui_is_raw_image &&
                                                comp->ui_image_type == 3 &&
                                                comp->ui_fill_amount < 0.999f) {
                                                const float f =
                                                    std::clamp(comp->ui_fill_amount, 0.0f, 1.0f);
                                                draw_rect.width *= f;
                                                uv.width *= f;
                                            }
                                            ui_quads.push_back(proscenia::UiQuadItem{
                                                th, draw_rect, uv, draw_col, eff_alpha,
                                                eff_rot});
                                        }
                                    }
                                }
                                if (!cr_cull && cr_alpha > 0.01f && comp->ui_has_text &&
                                    rect.width >= 8.0f && rect.height >= 8.0f) {
                                    const bool is_tmp =
                                        comp->ui_is_tmp ||
                                        (comp->script_full_name.find("TMP") != std::string::npos ||
                                         comp->script_full_name.find("TMPro") !=
                                             std::string::npos ||
                                         comp->script_full_name.find("TextMeshPro") !=
                                             std::string::npos);
                                    const proscenia::Color live_txt_col =
                                        obj_bridge.read_live_ui_color(host, *comp, true, is_tmp);
                                    const proscenia::Color draw_txt_col{
                                        live_txt_col.r * cr_color.r,
                                        live_txt_col.g * cr_color.g,
                                        live_txt_col.b * cr_color.b,
                                        live_txt_col.a * cr_color.a * cr_alpha,
                                    };
                                    if (draw_txt_col.a <= 0.01f) continue;
                                    const std::string live =
                                        obj_bridge.read_live_ui_text(host, *comp);
                                    if (!live.empty()) {
                                        const float live_fs =
                                            obj_bridge.read_live_ui_font_size(host, *comp);
                                        const int32_t live_al =
                                            obj_bridge.read_live_ui_alignment(host, *comp);
                                        const float px = std::clamp(
                                            live_fs * ui_scale, 10.0f,
                                            std::max(14.0f, rect.height * 0.85f));
                                        const UiTextAlign align =
                                            map_text_alignment_full(live_al, is_tmp);
                                        const auto* font_nat =
                                            obj_bridge.read_live_ui_font(host, *comp);
                                        if (const auto* te = get_or_create_text_tex(
                                                live, px, static_cast<uint32_t>(rect.width),
                                                static_cast<uint32_t>(rect.height), align.horiz,
                                                font_nat)) {
                                            float tw = static_cast<float>(te->width);
                                            float th = static_cast<float>(te->height);
                                            if (tw > rect.width || th > rect.height) {
                                                const float s = std::min(
                                                    rect.width / std::max(1.0f, tw),
                                                    rect.height / std::max(1.0f, th));
                                                tw *= s;
                                                th *= s;
                                            }
                                            float tx = rect.x + (rect.width - tw) * 0.5f;
                                            if (align.horiz == kCTTextAlignmentLeft) tx = rect.x;
                                            else if (align.horiz == kCTTextAlignmentRight) {
                                                tx = rect.x + rect.width - tw;
                                            }
                                            float ty = rect.y + (rect.height - th) * 0.5f;
                                            if (align.vert == 0) ty = rect.y;
                                            else if (align.vert == 2) {
                                                ty = rect.y + rect.height - th;
                                            }
                                            if (diag_ui && frame_idx == 35) {
                                                std::printf("[TXT-DRAW] go=\"%s\" text=\"%s\" "
                                                            "raw_al=%d tmp=%d px=%.1f "
                                                            "r=(%.0f,%.0f,%.0f,%.0f) "
                                                            "col=(%.2f,%.2f,%.2f,%.2f) "
                                                            "l=(%.2f,%.2f,%.2f) cr=(%.2f,%.2f,%.2f) "
                                                            "al=(%d,%d) a=%.2f\n",
                                                            go->name_utf8.c_str(), live.c_str(),
                                                            live_al, is_tmp ? 1 : 0, px, tx, ty, tw,
                                                            th, draw_txt_col.r, draw_txt_col.g,
                                                            draw_txt_col.b, draw_txt_col.a,
                                                            live_txt_col.r, live_txt_col.g,
                                                            live_txt_col.b, cr_color.r, cr_color.g,
                                                            cr_color.b,
                                                            static_cast<int>(align.horiz),
                                                            align.vert, eff_alpha);
                                            }
                                            ui_quads.push_back(proscenia::UiQuadItem{
                                                te->handle, proscenia::Rect{tx, ty, tw, th},
                                                proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f},
                                                draw_txt_col, eff_alpha, eff_rot});
                                            ++ui_text_count;
                                        }
                                    }
                                }
                            }
                        }

                        if (active_layout) {
                            std::vector<const proscenia::NativeAssetObject*> layout_children;
                            std::vector<const proscenia::NativeAssetObject*> free_children;
                            std::vector<proscenia::Vec2> child_sizes;
                            std::vector<proscenia::Vec2> child_flex;
                            for (const auto* ch_tr : tr->children) {
                                if (!ch_tr || !ch_tr->owner_go || !ch_tr->owner_go->active_self ||
                                    ch_tr->class_id != 224) {
                                    continue;
                                }
                                const auto le = get_layout_elem(ch_tr->owner_go);
                                if (le.ignore_layout) {
                                    free_children.push_back(ch_tr->owner_go);
                                    continue;
                                }
                                layout_children.push_back(ch_tr->owner_go);
                                const proscenia::Rect nat_r = compute_rect(ch_tr, rect);
                                const proscenia::Vec2 pref = measure_preferred(
                                    measure_preferred, ch_tr->owner_go, rect, depth + 1);
                                const float cw =
                                    (active_layout->control_width || nat_r.width < 1.0f)
                                        ? pref.x
                                        : nat_r.width;
                                const float ch =
                                    (active_layout->control_height || nat_r.height < 1.0f)
                                        ? pref.y
                                        : nat_r.height;
                                child_sizes.push_back(
                                    proscenia::Vec2{std::max(1.0f, cw), std::max(1.0f, ch)});
                                child_flex.push_back(proscenia::Vec2{
                                    le.has_element && le.flexible_width > 0.0f ? le.flexible_width
                                                                               : 0.0f,
                                    le.has_element && le.flexible_height > 0.0f
                                        ? le.flexible_height
                                        : 0.0f,
                                });
                            }
                            proscenia::LayoutGroupSpec scaled = *active_layout;
                            scaled.padding_left *= ui_scale;
                            scaled.padding_right *= ui_scale;
                            scaled.padding_top *= ui_scale;
                            scaled.padding_bottom *= ui_scale;
                            scaled.spacing *= ui_scale;
                            scaled.grid_spacing = {scaled.grid_spacing.x * ui_scale,
                                                   scaled.grid_spacing.y * ui_scale};
                            scaled.cell_size = {scaled.cell_size.x * ui_scale,
                                                scaled.cell_size.y * ui_scale};
                            const auto solved = proscenia::solve_layout_group_children(
                                rect, scaled, child_sizes, child_flex);
                            for (const auto* fgo : free_children) {
                                fn(fn, fgo, rect, eff_alpha, eff_interact, eff_blocks, nullptr,
                                   eff_rot, depth + 1, dump_tree, next_inside_interactive, false,
                                   eff_sx, eff_sy);
                            }
                            for (size_t ci = 0; ci < layout_children.size(); ++ci) {
                                fn(fn, layout_children[ci], rect, eff_alpha, eff_interact,
                                   eff_blocks, &solved[ci], eff_rot, depth + 1, dump_tree,
                                   next_inside_interactive, false, eff_sx, eff_sy);
                            }
                        } else {
                            for (const auto* ch_tr : tr->children) {
                                if (ch_tr && ch_tr->owner_go) {
                                    fn(fn, ch_tr->owner_go, rect, eff_alpha, eff_interact,
                                       eff_blocks, nullptr, eff_rot, depth + 1, dump_tree,
                                       next_inside_interactive, false, eff_sx, eff_sy);
                                }
                            }
                        }

                        if (push_scissor) {
                            flush_ui_quads();
                            scissor_stack.pop_back();
                            metal.set_scissor_rect(scissor_stack.empty() ? nullptr
                                                                         : &scissor_stack.back());
                        }
                    };

                    for (const auto& rc : root_canvases) {
                        while (next_world_mesh < world_meshes.size()) {
                            const auto& wm = world_meshes[next_world_mesh];
                            bool before = false;
                            if (std::fabs(wm.cam.depth - rc.cam_depth) > 1e-4f) {
                                before = (wm.cam.depth < rc.cam_depth);
                            } else if (wm.mr->sorting_layer_id != rc.sorting_layer_id) {
                                before = (wm.mr->sorting_layer_id < rc.sorting_layer_id);
                            } else if (wm.sort_order != rc.sorting_order) {
                                before = (wm.sort_order < rc.sorting_order);
                            }
                            if (!before) break;
                            flush_ui_quads();
                            draw_world_mesh(wm);
                            ++next_world_mesh;
                        }
                        ui_scale = vh / 1080.0f;
                        for (const auto* c : rc.go->components) {
                            if (c && c->class_id == 114 && c->enabled &&
                                c->canvas_scale_mode == 1 &&
                                c->canvas_ref_resolution.x > 1.0f &&
                                c->canvas_ref_resolution.y > 1.0f) {
                                const float log_w = std::log2(vw / c->canvas_ref_resolution.x);
                                const float log_h = std::log2(vh / c->canvas_ref_resolution.y);
                                const float m = c->canvas_match_wh;
                                ui_scale = std::pow(2.0f, log_w * (1.0f - m) + log_h * m);
                                break;
                            }
                        }
                        pref_memo.clear();
                        canvas_hits_start = ui_hits.size();
                        walk_ui(walk_ui, rc.go, root_rect, rc.anc_alpha, rc.anc_interact,
                                rc.anc_blocks, &root_rect, 0.0f, 0, /*dump_tree=*/false, false,
                                true, ui_scale, ui_scale);
                    }
                    while (next_world_mesh < world_meshes.size()) {
                        flush_ui_quads();
                        draw_world_mesh(world_meshes[next_world_mesh]);
                        ++next_world_mesh;
                    }
                    if (!deferred_overlays.empty()) {
                        std::stable_sort(deferred_overlays.begin(), deferred_overlays.end(),
                                         [](const DeferredOverlayCanvas& a,
                                            const DeferredOverlayCanvas& b) {
                                             return a.sorting_order < b.sorting_order;
                                         });
                        for (const auto& ov : deferred_overlays) {
                            ui_scale = ov.scale_x;
                            pref_memo.clear();
                            canvas_hits_start = ui_hits.size();
                            walk_ui(walk_ui, ov.go, ov.rect, ov.alpha, ov.interact, ov.blocks,
                                    &ov.rect, ov.rot, 1, /*dump_tree=*/false, false, true,
                                    ov.scale_x, ov.scale_y);
                        }
                    }
                    flush_ui_quads();
                    if (ui_quad_total != last_ui_quads || ui_text_count != last_ui_texts ||
                        ui_button_count != last_buttons ||
                        ui_nine_slice_count != last_nine_slices) {
                        last_ui_quads = ui_quad_total;
                        last_ui_texts = ui_text_count;
                        last_buttons = ui_button_count;
                        last_nine_slices = ui_nine_slice_count;
                        std::printf("[UI] quads=%zu nine_slices=%zu texts=%zu buttons=%zu "
                                    "canvases=%zu frame=%d\n",
                                    last_ui_quads, last_nine_slices, last_ui_texts, last_buttons,
                                    root_canvases.size(), frame_idx);
                    }
                    if (diag_ui && (frame_idx == 20 || frame_idx == 65 || frame_idx == 140)) {
                        for (const auto& up : obj_bridge.objects()) {
                            const auto* go = up.get();
                            if (!go || go->class_id != 1) continue;
                            bool has_c = false;
                            bool has_cg = false;
                            float alpha = -1.0f;
                            bool touched = false;
                            for (const auto* c : go->components) {
                                if (!c) continue;
                                if (c->class_id == 223) has_c = true;
                                if (c->class_id == 225) {
                                    has_cg = true;
                                    alpha = c->canvas_alpha;
                                    touched = c->canvas_alpha_touched;
                                }
                            }
                            if (!has_c) continue;
                            if (frame_idx == 140 && go->name_utf8 != "Dialogue" &&
                                go->name_utf8 != "ContinueInputUI" && go->name_utf8 != "TitleUI" &&
                                go->name_utf8 != "ClickThroughPanel") {
                                continue;
                            }
                            std::printf("[UI-DIAG@%d] canvas=\"%s\" active=%d prefab=%d has_cg=%d "
                                        "alpha=%.2f touched=%d children=%zu\n",
                                        frame_idx, go->name_utf8.c_str(), go->active_self ? 1 : 0,
                                        go->is_prefab_template ? 1 : 0, has_cg ? 1 : 0, alpha,
                                        touched ? 1 : 0,
                                        go->transform ? go->transform->children.size() : 0u);
                        }
                        size_t n_lg = 0, n_btn = 0, n_txt = 0;
                        std::string sample_txt;
                        for (const auto& up : obj_bridge.objects()) {
                            const auto* c = up.get();
                            if (!c || c->class_id != 114) continue;
                            if (c->layout_group.kind != proscenia::LayoutGroupKind::None) ++n_lg;
                            if (c->is_button) ++n_btn;
                            if (c->ui_has_text) {
                                ++n_txt;
                                if (sample_txt.empty() && !c->ui_text.empty()) {
                                    sample_txt = c->ui_text;
                                }
                            }
                        }
                        std::printf("[UI-DIAG] components layout_groups=%zu buttons=%zu texts=%zu "
                                    "sample_text=\"%s\"\n",
                                    n_lg, n_btn, n_txt, sample_txt.c_str());
                    }
                    if (dump_diag_go) {
                        if (const auto* target = obj_bridge.find_go_by_name(diag_go_name)) {
                            ui_scale = vh / 1080.0f;
                            for (const auto* c : target->components) {
                                if (c && c->class_id == 114 && c->enabled &&
                                    c->canvas_scale_mode == 1 &&
                                    c->canvas_ref_resolution.x > 1.0f &&
                                    c->canvas_ref_resolution.y > 1.0f) {
                                    const float lw = std::log2(vw / c->canvas_ref_resolution.x);
                                    const float lh = std::log2(vh / c->canvas_ref_resolution.y);
                                    ui_scale = std::pow(2.0f, lw * (1.0f - c->canvas_match_wh) +
                                                                  lh * c->canvas_match_wh);
                                    break;
                                }
                            }
                            pref_memo.clear();
                            walk_ui(walk_ui, target, root_rect, 1.0f, true, true, &root_rect, 0.0f,
                                    0, /*dump_tree=*/true, false, true, ui_scale, ui_scale);
                        }
                    }
                }

                metal.end_frame();
                if (capture_this_frame) {
                    auto px_r = metal.readback_rgba8();
                    for (const auto& [df, dp] : dump_frames) {
                        if (df != frame_idx) continue;
                        if (px_r) {
                            const bool ok = save_rgba8_png(dp, cur_w, cur_h, px_r.value());
                            std::printf("[DUMP] frame=%d %ux%u -> %s (ok=%d)\n",
                                        frame_idx, cur_w, cur_h, dp.c_str(), ok ? 1 : 0);
                        } else {
                            std::printf("[DUMP] frame=%d readback failed: %s\n",
                                        frame_idx, px_r.error().message.c_str());
                        }
                    }
                }
                obj_bridge.end_input_frame();
                ++frame_idx;
            }
        }

        obj_bridge.invoke_application_quit(host);

        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();
        proscenia_script_stats_t stats{};
        (void)host->vtable->get_stats(host, &stats);
        std::printf("player_summary product=\"%s\" init_invoked=%zu frames=%d drawables=%llu "
                    "ui_quads=%zu ui_texts=%zu buttons=%zu clicks=%llu "
                    "tex_bound=%llu tex_uploaded=%llu active_bg=\"%s\" "
                    "audio_plays=%llu audio_voices=%llu assemblies=%llu "
                    "method_invokes=%llu icall_invokes=%llu elapsed_ms=%lld\n",
                    app_info.product.c_str(), init_invoked_total, frame_idx,
                    static_cast<unsigned long long>(metal.presented_drawables()),
                    last_ui_quads, last_ui_texts, last_buttons,
                    static_cast<unsigned long long>(button_clicks),
                    static_cast<unsigned long long>(tex_bound_events),
                    static_cast<unsigned long long>(tex_uploaded),
                    active_bg_key.empty() ? "" : gpu_textures.at(active_bg_key).name.c_str(),
                    static_cast<unsigned long long>(audio_play_events),
                    static_cast<unsigned long long>(audio_voices_started),
                    static_cast<unsigned long long>(stats.loaded_assemblies),
                    static_cast<unsigned long long>(stats.method_invokes),
                    static_cast<unsigned long long>(stats.icall_invokes),
                    static_cast<long long>(elapsed_ms));

        for (auto h : mask_rt_pool) {
            metal.destroy_texture(h);
        }
        for (auto& [k, e] : text_textures) {
            metal.destroy_texture(e.handle);
        }
        for (auto& [k, e] : gpu_textures) {
            metal.destroy_texture(e.handle);
        }
        metal.shutdown();
        [window close];
#if defined(PROSCENIA_HAS_AVAUDIO)
        if (audio_ready) {
            audio.stop_all();
            audio.shutdown();
        }
#endif
        obj_bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
        return (metal.presented_drawables() > 0) ? 0 : 1;
    }
}
