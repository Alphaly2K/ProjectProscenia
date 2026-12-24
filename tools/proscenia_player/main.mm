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
#include "proscenia/engine/player_frame_renderer.hpp"
#include "proscenia/engine/runtime.hpp"
#include "proscenia/engine/ui_layout.hpp"
#include "proscenia/engine/ui_scene_utils.hpp"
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

using proscenia::compute_slider_norm;
using proscenia::normalize_font_key;
using proscenia::resolve_ui_click_target;
using proscenia::UiHitEntry;

CTTextAlignment to_ct_alignment(int32_t horiz) noexcept {
    if (horiz == 0) return kCTTextAlignmentLeft;
    if (horiz == 2) return kCTTextAlignmentRight;
    if (horiz == 3) return kCTTextAlignmentJustified;
    return kCTTextAlignmentCenter;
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
                    std::printf("[FONT] embedded font name=\"%s\"\n", fa.name.c_str());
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
    // Convert CoreGraphics premultiplied white glyphs to straight white RGBA8 (keeping RGB=255 even
    // on alpha=0 texels so bilinear filtering never bleeds black fringes onto glyph edges).
    for (size_t i = 0; i < out_pixels.size(); i += 4u) {
        out_pixels[i + 0u] = 255u;
        out_pixels[i + 1u] = 255u;
        out_pixels[i + 2u] = 255u;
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
                         "[--wire-dllhost=<dylib>] [--wire-dll-dir=<dir>] "
                         "[--wire-map=<pinvoke_key>:<dll>:<export>:<sig>] "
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
        int diag_go_frame = 25;
        std::string invoke_beh_spec;
        int min_loading_ms = 600;
        bool explicit_min_loading = false;
        std::string vorbis_dir;
        std::string wire_dylib;
        std::string wire_dll_dir;
        struct WireMapArg {
            std::string key;
            std::string dll;
            std::string exp;
            std::string sig;
        };
        std::vector<WireMapArg> wire_maps;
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
                const std::string s = parse_str_flag(arg, "--diag-go=");
                const auto colon = s.find(':');
                if (colon != std::string::npos && colon + 1u < s.size()) {
                    diag_go_frame = std::max(0, std::atoi(s.substr(0, colon).c_str()));
                    diag_go_name = s.substr(colon + 1u);
                } else {
                    diag_go_name = s;
                }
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
            } else if (arg.starts_with("--wire-dllhost=")) {
                wire_dylib = parse_str_flag(arg, "--wire-dllhost=");
            } else if (arg.starts_with("--wire-dll-dir=")) {
                wire_dll_dir = parse_str_flag(arg, "--wire-dll-dir=");
            } else if (arg.starts_with("--wire-map=")) {
                // Parse from the right so C# "Ns.Class::Method" keeps its internal "::".
                const std::string spec = parse_str_flag(arg, "--wire-map=");
                const auto c3 = spec.rfind(':');
                const auto c2 = (c3 != std::string::npos && c3 > 0u) ? spec.rfind(':', c3 - 1u)
                                                                     : std::string::npos;
                const auto c1 = (c2 != std::string::npos && c2 > 0u) ? spec.rfind(':', c2 - 1u)
                                                                     : std::string::npos;
                if (c1 != std::string::npos && c2 != std::string::npos && c3 != std::string::npos &&
                    c1 > 0u && c2 > c1 + 1u && c3 > c2 + 1u && c3 + 1u < spec.size()) {
                    wire_maps.push_back(WireMapArg{
                        spec.substr(0u, c1),
                        spec.substr(c1 + 1u, c2 - c1 - 1u),
                        spec.substr(c2 + 1u, c3 - c2 - 1u),
                        spec.substr(c3 + 1u),
                    });
                } else {
                    std::fprintf(stderr, "warning: ignoring malformed --wire-map=%s\n",
                                 spec.c_str());
                }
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
            ~SteamProviderDetachGuard() {
                proscenia_leanclr_set_steamworks_provider(nullptr);
                proscenia_leanclr_shutdown_wire_dllhost();
            }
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
        if (!wire_dylib.empty()) {
            const std::string eff_dir =
                wire_dll_dir.empty() ? (fs::path(data_dir) / "Plugins" / "x86_64").string()
                                     : wire_dll_dir;
            if (proscenia_leanclr_enable_wire_dllhost(wire_dylib.c_str(), eff_dir.c_str()) == 0) {
                std::printf("[WIRE] enabled dllhost=%s dir=%s\n", wire_dylib.c_str(),
                            eff_dir.c_str());
                for (const auto& wm : wire_maps) {
                    const int rc = proscenia_leanclr_register_wire_dll_export(
                        wm.key.c_str(), wm.dll.c_str(), wm.exp.c_str(), wm.sig.c_str());
                    std::printf("[WIRE] map %s -> %s!%s (%s) rc=%d\n", wm.key.c_str(),
                                wm.dll.c_str(), wm.exp.c_str(), wm.sig.c_str(), rc);
                }
            } else {
                std::fprintf(stderr, "warning: failed to enable --wire-dllhost=%s\n",
                             wire_dylib.c_str());
            }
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
        uint64_t tex_bound_events = 0;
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
        EmbeddedFontRegistry font_registry;
        font_registry.load_from_assets(assets);
        std::printf("[FONT] registered %zu embedded font descriptors (%zu keys)\n",
                    font_registry.owned_descs.size(), font_registry.by_key.size());
        proscenia::PlayerRendererConfig render_cfg{};
        render_cfg.max_texture_dim = 8192u;
        render_cfg.max_rt_dim = 4096u;
        render_cfg.flip_rt_v = false;
        render_cfg.bg_cover_close_aspect = false;
        render_cfg.min_loading_ms = min_loading_ms;
        proscenia::TextRasterizerOps text_ops{};
        text_ops.has_embedded_font = [&](std::string_view norm_key) -> bool {
            return font_registry.by_key.contains(std::string(norm_key));
        };
        text_ops.measure = [&](std::string_view clean_utf8, float px_size, float max_w,
                               std::string_view font_name, proscenia::Vec2& out_size) -> bool {
            out_size = measure_text_size_ct(std::string(clean_utf8), px_size, max_w,
                                            &font_registry, std::string(font_name));
            return out_size.x > 0.0f && out_size.y > 0.0f;
        };
        text_ops.rasterize = [&](std::string_view clean_utf8, float px_size, uint32_t max_w,
                                 uint32_t max_h, int32_t horiz_align, std::string_view font_name,
                                 std::vector<uint8_t>& out_rgba, uint32_t& out_w,
                                 uint32_t& out_h) -> bool {
            return rasterize_text_rgba8(std::string(clean_utf8), px_size, max_w, max_h,
                                        to_ct_alignment(horiz_align), out_rgba, out_w, out_h,
                                        &font_registry, std::string(font_name));
        };
        proscenia::PlayerFrameRenderer frame_renderer(assets, obj_bridge, render_cfg,
                                                      std::move(text_ops));

        obj_bridge.set_texture_bound_callback(
            [&](const proscenia::NativeAssetObject& mat, int32_t name_id,
                const proscenia::NativeAssetObject& tex) {
                ++tex_bound_events;
                frame_renderer.enqueue_texture(proscenia::BoundTextureRequest{
                    tex.file_key, tex.path_id, name_id,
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

        // 8. Main 60 FPS interactive loop.
        const auto t0 = std::chrono::steady_clock::now();
        auto last_frame_t = t0;
        constexpr double kSplashDurationMs = 1200.0;
        bool splash_active = !skip_splash;
        double splash_elapsed_ms = 0.0;
        int frame_idx = 0;
        bool quit_requested = false;
        std::vector<UiHitEntry> ui_hits;
        const proscenia::NativeAssetObject* active_slider_comp = nullptr;
        proscenia::Rect active_slider_rect{};
        int32_t active_slider_dir = 0;
        std::vector<const proscenia::NativeAssetObject*> active_pointer_comps;
        std::vector<const proscenia::NativeAssetObject*> auto_pointer_comps;
        int auto_release_frame = -1;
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
                                const auto hit = resolve_ui_click_target(ui_hits, mx, my_top);
                                if (hit.blocked) {
                                    std::printf("[UI] Click blocked by \"%s\"\n",
                                                hit.blocked_name.c_str());
                                } else if (hit.hit) {
                                    if (hit.primary_comp) {
                                        err_buf[0] = '\0';
                                        bool ok = false;
                                        if (hit.primary_slider) {
                                            active_slider_comp = hit.primary_comp;
                                            active_slider_rect = hit.primary_value_rect;
                                            active_slider_dir = hit.primary_slider_dir;
                                            const bool has_span =
                                                (active_slider_dir == 2 || active_slider_dir == 3)
                                                    ? (active_slider_rect.height > 1.0f)
                                                    : (active_slider_rect.width > 1.0f);
                                            if (has_span) {
                                                const float vnorm = compute_slider_norm(
                                                    active_slider_rect, active_slider_dir, mx,
                                                    my_top);
                                                ok = obj_bridge.invoke_slider_set(
                                                    host, hit.primary_comp, vnorm, &err);
                                            }
                                        } else {
                                            ok = obj_bridge.invoke_button_click(
                                                host, hit.primary_comp, &err);
                                        }
                                        ++button_clicks;
                                        std::printf("[UI] %s name=\"%s\" ok=%d %s\n",
                                                    hit.primary_slider ? "Slider.value"
                                                                       : "Button.onClick",
                                                    hit.hit_name.c_str(), ok ? 1 : 0, err_buf);
                                        for (const auto* sib : hit.pointer_comps) {
                                            err_buf[0] = '\0';
                                            (void)obj_bridge.invoke_pointer_handler(host, sib, &err,
                                                                                    0x3u);
                                            active_pointer_comps.push_back(sib);
                                        }
                                    } else {
                                        for (const auto* sib : hit.pointer_comps) {
                                            err_buf[0] = '\0';
                                            const bool ok = obj_bridge.invoke_pointer_handler(
                                                host, sib, &err, 0x3u);
                                            active_pointer_comps.push_back(sib);
                                            ++button_clicks;
                                            std::printf("[UI] Pointer.Down name=\"%s\" ok=%d %s\n",
                                                        hit.hit_name.c_str(), ok ? 1 : 0, err_buf);
                                        }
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
                                    if (h.comp == pc) {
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
                            if (h.comp == pc) {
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
                            const auto hit = resolve_ui_click_target(ui_hits, cx, cy);
                            if (hit.blocked) {
                                std::printf("[UI] auto Click blocked by \"%s\"\n",
                                            hit.blocked_name.c_str());
                            } else if (hit.hit) {
                                if (hit.primary_comp) {
                                    err_buf[0] = '\0';
                                    bool ok = false;
                                    if (hit.primary_slider) {
                                        const float norm = compute_slider_norm(
                                            hit.primary_value_rect, hit.primary_slider_dir, cx, cy);
                                        ok = obj_bridge.invoke_slider_set(host, hit.primary_comp,
                                                                          norm, &err);
                                    } else {
                                        ok = obj_bridge.invoke_button_click(host, hit.primary_comp,
                                                                            &err);
                                    }
                                    ++button_clicks;
                                    std::printf("[UI] auto %s name=\"%s\" ok=%d %s\n",
                                                hit.primary_slider ? "Slider.value"
                                                                   : "Button.onClick",
                                                hit.hit_name.c_str(), ok ? 1 : 0, err_buf);
                                    for (const auto* sib : hit.pointer_comps) {
                                        err_buf[0] = '\0';
                                        (void)obj_bridge.invoke_pointer_handler(host, sib, &err,
                                                                                0x3u);
                                        auto_pointer_comps.push_back(sib);
                                    }
                                } else {
                                    for (const auto* sib : hit.pointer_comps) {
                                        err_buf[0] = '\0';
                                        const bool ok = obj_bridge.invoke_pointer_handler(
                                            host, sib, &err, 0x3u);
                                        auto_pointer_comps.push_back(sib);
                                        ++button_clicks;
                                        std::printf("[UI] auto Pointer.Down name=\"%s\" ok=%d %s\n",
                                                    hit.hit_name.c_str(), ok ? 1 : 0, err_buf);
                                    }
                                }
                                auto_release_frame = frame_idx + 3;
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

                frame_renderer.upload_queued_textures(metal, frame_idx);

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
                    if (const auto* te = frame_renderer.get_or_create_text_tex(
                            metal, app_info.product, title_px, static_cast<uint32_t>(vw * 0.85f),
                            static_cast<uint32_t>(vh * 0.25f), 1)) {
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
                    if (const auto* se = frame_renderer.get_or_create_text_tex(
                            metal, "Powered by Proscenia", sub_px, static_cast<uint32_t>(vw * 0.6f),
                            static_cast<uint32_t>(vh * 0.12f), 1)) {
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
                    proscenia::PlayerFrameDiag frame_diag{};
                    frame_diag.diag_ui = diag_ui;
                    frame_diag.dump_diag_go = (!diag_go_name.empty() && frame_idx == diag_go_frame);
                    frame_diag.diag_go_name = diag_go_name;
                    const auto fstats = frame_renderer.render_frame(
                        metal, host, vw, vh, cur_w, cur_h, frame_idx, total_ms, ui_hits,
                        frame_diag);
                    if (fstats.ui_quads != last_ui_quads || fstats.ui_texts != last_ui_texts ||
                        fstats.ui_buttons != last_buttons ||
                        fstats.ui_nine_slices != last_nine_slices) {
                        last_ui_quads = fstats.ui_quads;
                        last_ui_texts = fstats.ui_texts;
                        last_buttons = fstats.ui_buttons;
                        last_nine_slices = fstats.ui_nine_slices;
                        std::printf("[UI] quads=%zu nine_slices=%zu texts=%zu buttons=%zu "
                                    "canvases=%zu frame=%d\n",
                                    last_ui_quads, last_nine_slices, last_ui_texts, last_buttons,
                                    fstats.canvases, frame_idx);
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
                    static_cast<unsigned long long>(frame_renderer.tex_uploaded_count()),
                    frame_renderer.active_bg_key().c_str(),
                    static_cast<unsigned long long>(audio_play_events),
                    static_cast<unsigned long long>(audio_voices_started),
                    static_cast<unsigned long long>(stats.loaded_assemblies),
                    static_cast<unsigned long long>(stats.method_invokes),
                    static_cast<unsigned long long>(stats.icall_invokes),
                    static_cast<long long>(elapsed_ms));

        frame_renderer.destroy_gpu_resources(metal);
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
