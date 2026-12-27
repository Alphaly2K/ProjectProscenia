#include "apple_platform_media.hpp"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <ImageIO/ImageIO.h>
#if defined(PROSCENIA_HAS_WEBP)
#include <webp/decode.h>
#endif

#include "proscenia/assets/asset_bundle.hpp"
#include "proscenia/assets/asset_database.hpp"
#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/assets/serialized_file.hpp"
#include "proscenia/engine/ui_scene_utils.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace proscenia {

namespace {

CTTextAlignment to_ct_alignment(int32_t horiz) noexcept {
    if (horiz == 0) return kCTTextAlignmentLeft;
    if (horiz == 2) return kCTTextAlignmentRight;
    if (horiz == 3) return kCTTextAlignmentJustified;
    return kCTTextAlignmentCenter;
}

} // namespace

struct PlatformMediaAdapter::Impl {
    mutable std::vector<CTFontDescriptorRef> owned_descs;
    mutable std::unordered_map<std::string, CTFontDescriptorRef> by_key;
    mutable std::vector<std::pair<std::string, std::string>> pending_font_bundles;

    ~Impl() {
        for (auto d : owned_descs) {
            if (d) CFRelease(d);
        }
    }

    void add_key(std::string_view raw, CTFontDescriptorRef desc) const {
        if (raw.empty() || !desc) return;
        std::string k = normalize_font_key(raw);
        if (!k.empty()) by_key.emplace(std::move(k), desc);
    }

    void register_font_bytes(const FontAsset& fa) const {
        if (fa.font_data.empty()) return;
        CFDataRef cf_data = CFDataCreate(kCFAllocatorDefault, fa.font_data.data(),
                                         static_cast<CFIndex>(fa.font_data.size()));
        if (!cf_data) return;
        CFArrayRef descs = CTFontManagerCreateFontDescriptorsFromData(cf_data);
        CFRelease(cf_data);
        if (!descs || CFArrayGetCount(descs) <= 0) {
            if (descs) CFRelease(descs);
            return;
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

    void try_load_matching_font_bundle(const std::string& norm_key) const {
        if (norm_key.size() < 4u || pending_font_bundles.empty()) return;
        for (auto it = pending_font_bundles.begin(); it != pending_font_bundles.end();) {
            if (it->first.find(norm_key) == std::string::npos) {
                ++it;
                continue;
            }
            const std::string bpath = it->second;
            it = pending_font_bundles.erase(it);
            auto dir_r = AssetBundleDirectory::parse_file(bpath);
            if (!dir_r) continue;
            const auto& dir = dir_r.value();
            for (const auto& node : dir.nodes) {
                if (node.path.ends_with(".resS") || node.path.ends_with(".resource")) continue;
                auto bytes_r = dir.extract_node_from_file(bpath, node.path);
                if (!bytes_r) continue;
                auto sf_r = SerializedFile::parse(bytes_r.value());
                if (!sf_r) continue;
                const auto& sf = sf_r.value();
                for (const auto& obj : sf.objects) {
                    if (obj.class_id != 128) continue;
                    auto pl_r = sf.object_payload(bytes_r.value(), obj);
                    if (!pl_r) continue;
                    auto fr = decode_font(pl_r.value(), sf.header.big_endian);
                    if (!fr || fr.value().font_data.empty()) continue;
                    register_font_bytes(fr.value());
                    // Also bind the requested normalized key so TMP_FontAsset names like
                    // "TsukushiMincho" resolve even if the embedded TTF uses a longer face name.
                    if (!owned_descs.empty() && !by_key.contains(norm_key)) {
                        by_key.emplace(norm_key, owned_descs.back());
                    }
                }
            }
            if (by_key.contains(norm_key)) break;
        }
    }

    CTFontRef create_font_with_cascade(CTFontDescriptorRef base_desc, CTFontRef fallback_font,
                                       CGFloat font_px) const {
        if (!base_desc) return nullptr;
        if (fallback_font) {
            CTFontDescriptorRef fb_desc = CTFontCopyFontDescriptor(fallback_font);
            if (fb_desc) {
                CFArrayRef cascade = CFArrayCreate(
                    kCFAllocatorDefault, reinterpret_cast<const void**>(&fb_desc), 1,
                    &kCFTypeArrayCallBacks);
                if (cascade) {
                    NSDictionary* attrs = @{
                        (__bridge NSString*)kCTFontCascadeListAttribute:
                            (__bridge NSArray*)cascade,
                    };
                    CTFontDescriptorRef with_fb = CTFontDescriptorCreateCopyWithAttributes(
                        base_desc, (__bridge CFDictionaryRef)attrs);
                    CFRelease(cascade);
                    CFRelease(fb_desc);
                    if (with_fb) {
                        CTFontRef out = CTFontCreateWithFontDescriptor(with_fb, font_px, nullptr);
                        CFRelease(with_fb);
                        if (out) return out;
                    }
                } else {
                    CFRelease(fb_desc);
                }
            }
        }
        return CTFontCreateWithFontDescriptor(base_desc, font_px, nullptr);
    }

    CTFontRef create_font(const std::string& preferred_name, CGFloat font_px) const {
        CTFontRef sys = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, font_px, nullptr);
        if (!sys) sys = CTFontCreateWithName(CFSTR("Helvetica"), font_px, nullptr);
        if (preferred_name.empty()) return sys;
        const std::string norm = normalize_font_key(preferred_name);
        auto it = by_key.find(norm);
        if (it == by_key.end()) {
            try_load_matching_font_bundle(norm);
            it = by_key.find(norm);
        }
        if (it != by_key.end()) {
            if (CTFontRef out = create_font_with_cascade(it->second, sys, font_px)) {
                if (sys) CFRelease(sys);
                return out;
            }
            return sys;
        }
        // Serif / Mincho system fallback (e.g. TsukushiMincho / SourceHanSerifSC / ShipporiMincho)
        // when no embedded TTF is present in static assets or StreamingAssets font bundles.
        const bool want_serif =
            norm.find("mincho") != std::string::npos || norm.find("serif") != std::string::npos ||
            norm.find("song") != std::string::npos || norm.find("ming") != std::string::npos ||
            norm.find("myungjo") != std::string::npos;
        if (want_serif) {
            static const CFStringRef kSerifCandidates[] = {
                CFSTR("HiraMinProN-W3"),
                CFSTR("YuMin-Medium"),
                CFSTR("Times-Roman"),
            };
            for (CFStringRef cand : kSerifCandidates) {
                CTFontDescriptorRef sdesc = CTFontDescriptorCreateWithNameAndSize(cand, font_px);
                if (!sdesc) continue;
                CTFontRef out = create_font_with_cascade(sdesc, sys, font_px);
                CFRelease(sdesc);
                if (out) {
                    if (sys) CFRelease(sys);
                    return out;
                }
            }
        }
        return sys;
    }

    Vec2 measure(const std::string& utf8, float px_size, float max_w,
                 const std::string& font_name) const {
        if (utf8.empty()) return Vec2{0.0f, 0.0f};
        @autoreleasepool {
            NSString* ns = [[NSString alloc] initWithBytes:utf8.data()
                                                    length:utf8.size()
                                                  encoding:NSUTF8StringEncoding];
            if (!ns || ns.length == 0) return Vec2{0.0f, 0.0f};
            const CGFloat font_px = static_cast<CGFloat>(std::clamp(px_size, 10.0f, 320.0f));
            CTFontRef font = create_font(font_name, font_px);
            if (!font) return Vec2{0.0f, 0.0f};
            NSDictionary* attrs = @{(__bridge NSString*)kCTFontAttributeName: (__bridge id)font};
            NSAttributedString* attr_str =
                [[NSAttributedString alloc] initWithString:ns attributes:attrs];
            CTFramesetterRef fs_ref =
                CTFramesetterCreateWithAttributedString((__bridge CFAttributedStringRef)attr_str);
            const CGFloat lim_w = (max_w > 16.0f) ? static_cast<CGFloat>(max_w) : 4096.0;
            CFRange fit = CFRangeMake(0, 0);
            const CGSize sz = CTFramesetterSuggestFrameSizeWithConstraints(
                fs_ref, CFRangeMake(0, static_cast<CFIndex>(attr_str.length)), nullptr,
                CGSizeMake(lim_w, 4096.0), &fit);
            const CGFloat line_h = CTFontGetAscent(font) + CTFontGetDescent(font) +
                                   std::max<CGFloat>(CTFontGetLeading(font), 0.0);
            CFRelease(fs_ref);
            CFRelease(font);
            return Vec2{
                static_cast<float>(std::ceil(std::max<CGFloat>(sz.width, 1.0) + 8.0)),
                static_cast<float>(std::ceil(std::max<CGFloat>(sz.height, line_h) + 8.0)),
            };
        }
    }

    bool rasterize(const std::string& utf8, float px_size, uint32_t max_w, uint32_t max_h,
                   int32_t horiz_align, const std::string& font_name,
                   std::vector<uint8_t>& out_pixels, uint32_t& out_w, uint32_t& out_h,
                   const std::vector<uint8_t>* char_alpha = nullptr,
                   const std::vector<uint8_t>* char_rgba = nullptr,
                   const std::vector<float>* char_size_px = nullptr) const {
        if (utf8.empty()) return false;
        @autoreleasepool {
            NSString* ns = [[NSString alloc] initWithBytes:utf8.data()
                                                    length:utf8.size()
                                                  encoding:NSUTF8StringEncoding];
            if (!ns || ns.length == 0) return false;

            const bool use_rgba = (char_rgba && !char_rgba->empty() && (char_rgba->size() % 4u == 0u));
            const bool use_sizes = (char_size_px && !char_size_px->empty());
            const CGFloat base_req_px = static_cast<CGFloat>(std::clamp(px_size, 10.0f, 320.0f));
            auto apply_char_styles = [&](NSMutableAttributedString* mas, CGFloat cur_px) {
                const bool use_alpha = (!use_rgba && char_alpha && !char_alpha->empty());
                if (use_rgba || use_alpha) {
                    const size_t n_cp = use_rgba ? (char_rgba->size() / 4u) : char_alpha->size();
                    const NSUInteger ns_len = mas.length;
                    NSUInteger ns_pos = 0;
                    size_t cp_idx = 0;
                    NSUInteger run_start = 0;
                    uint32_t run_key = 0xFFFFFFFFu;
                    bool in_run = false;
                    auto flush_run = [&](NSUInteger end_pos) {
                        if (!in_run || run_key == 0xFFFFFFFFu || end_pos <= run_start) return;
                        const CGFloat r = static_cast<CGFloat>((run_key >> 24u) & 0xFFu) / 255.0;
                        const CGFloat g = static_cast<CGFloat>((run_key >> 16u) & 0xFFu) / 255.0;
                        const CGFloat b = static_cast<CGFloat>((run_key >> 8u) & 0xFFu) / 255.0;
                        const CGFloat a = static_cast<CGFloat>(run_key & 0xFFu) / 255.0;
                        CGColorRef col = CGColorCreateGenericRGB(r, g, b, a);
                        if (col) {
                            [mas addAttribute:(__bridge NSString*)kCTForegroundColorAttributeName
                                        value:(__bridge id)col
                                        range:NSMakeRange(run_start, end_pos - run_start)];
                            CGColorRelease(col);
                        }
                    };
                    while (ns_pos < ns_len && cp_idx < n_cp) {
                        const unichar u = [ns characterAtIndex:ns_pos];
                        const NSUInteger step =
                            (CFStringIsSurrogateHighCharacter(u) && ns_pos + 1u < ns_len) ? 2u : 1u;
                        uint32_t key = 0xFFFFFFFFu;
                        if (use_rgba) {
                            const uint32_t r = (*char_rgba)[cp_idx * 4u + 0u];
                            const uint32_t g = (*char_rgba)[cp_idx * 4u + 1u];
                            const uint32_t b = (*char_rgba)[cp_idx * 4u + 2u];
                            const uint32_t a = (*char_rgba)[cp_idx * 4u + 3u];
                            key = (r << 24u) | (g << 16u) | (b << 8u) | a;
                        } else {
                            key = 0xFFFFFF00u | static_cast<uint32_t>((*char_alpha)[cp_idx]);
                        }
                        if (!in_run) {
                            run_start = ns_pos;
                            run_key = key;
                            in_run = true;
                        } else if (key != run_key) {
                            flush_run(ns_pos);
                            run_start = ns_pos;
                            run_key = key;
                        }
                        ns_pos += step;
                        ++cp_idx;
                    }
                    flush_run(ns_pos);
                }
                if (use_sizes) {
                    const size_t n_cp = char_size_px->size();
                    const CGFloat scale_ratio =
                        (base_req_px > 1.0) ? (cur_px / base_req_px) : 1.0;
                    const NSUInteger ns_len = mas.length;
                    NSUInteger ns_pos = 0;
                    size_t cp_idx = 0;
                    NSUInteger run_start = 0;
                    int32_t run_q = -1;
                    bool in_run = false;
                    auto flush_sz = [&](NSUInteger end_pos) {
                        if (!in_run || run_q <= 0 || end_pos <= run_start) return;
                        const CGFloat sub_px = std::clamp<CGFloat>(
                            static_cast<CGFloat>(run_q) * 0.5 * scale_ratio, 8.0, 256.0);
                        if (std::fabs(sub_px - cur_px) < 0.25) return;
                        if (CTFontRef sub_font = create_font(font_name, sub_px)) {
                            [mas addAttribute:(__bridge NSString*)kCTFontAttributeName
                                        value:(__bridge id)sub_font
                                        range:NSMakeRange(run_start, end_pos - run_start)];
                            CFRelease(sub_font);
                        }
                    };
                    while (ns_pos < ns_len && cp_idx < n_cp) {
                        const unichar u = [ns characterAtIndex:ns_pos];
                        const NSUInteger step =
                            (CFStringIsSurrogateHighCharacter(u) && ns_pos + 1u < ns_len) ? 2u : 1u;
                        const int32_t q =
                            static_cast<int32_t>(std::round((*char_size_px)[cp_idx] * 2.0f));
                        if (!in_run) {
                            run_start = ns_pos;
                            run_q = q;
                            in_run = true;
                        } else if (q != run_q) {
                            flush_sz(ns_pos);
                            run_start = ns_pos;
                            run_q = q;
                        }
                        ns_pos += step;
                        ++cp_idx;
                    }
                    flush_sz(ns_pos);
                }
            };

            constexpr CGFloat kPad = 4.0;
            const CGFloat box_w = static_cast<CGFloat>(std::max<uint32_t>(16u, max_w));
            const CGFloat box_h = static_cast<CGFloat>(std::max<uint32_t>(16u, max_h));
            const CGFloat avail_w = std::max<CGFloat>(8.0, box_w - kPad * 2.0);
            const CGFloat avail_h = std::max<CGFloat>(8.0, box_h - kPad * 2.0);

            CTTextAlignment ct_align = to_ct_alignment(horiz_align);
            CTParagraphStyleSetting ps_setting{
                kCTParagraphStyleSpecifierAlignment, sizeof(ct_align), &ct_align};
            CTParagraphStyleRef pstyle = CTParagraphStyleCreate(&ps_setting, 1);
            const CGColorRef white = CGColorCreateGenericRGB(1.0, 1.0, 1.0, 1.0);

            CGFloat cur_px = static_cast<CGFloat>(std::clamp(px_size, 10.0f, 320.0f));
            CTFontRef font = nullptr;
            NSMutableAttributedString* attr_str = nil;
            CTFramesetterRef framesetter = nullptr;
            CGSize suggested = CGSizeZero;
            CGFloat min_line_h = 0.0;

            for (int attempt = 0; attempt < 12; ++attempt) {
                if (framesetter) CFRelease(framesetter);
                if (font) CFRelease(font);
                font = create_font(font_name, cur_px);
                if (!font) break;
                NSDictionary* attrs = @{
                    (__bridge NSString*)kCTFontAttributeName: (__bridge id)font,
                    (__bridge NSString*)kCTForegroundColorAttributeName: (__bridge id)white,
                    (__bridge NSString*)kCTParagraphStyleAttributeName: (__bridge id)pstyle,
                };
                attr_str = [[NSMutableAttributedString alloc] initWithString:ns attributes:attrs];
                if (use_rgba || use_sizes || (char_alpha && !char_alpha->empty())) {
                    apply_char_styles(attr_str, cur_px);
                }
                framesetter = CTFramesetterCreateWithAttributedString(
                    (__bridge CFAttributedStringRef)attr_str);
                const CFIndex total_len = static_cast<CFIndex>(attr_str.length);
                CFRange fit_range = CFRangeMake(0, 0);
                suggested = CTFramesetterSuggestFrameSizeWithConstraints(
                    framesetter, CFRangeMake(0, total_len), nullptr, CGSizeMake(avail_w, avail_h),
                    &fit_range);
                const CGFloat font_leading = std::max<CGFloat>(CTFontGetLeading(font), 0.0);
                min_line_h = CTFontGetAscent(font) + CTFontGetDescent(font) + font_leading;
                // Japanese OTF fonts (e.g. TsukushiMincho) can carry ~1em trailing leading on the
                // last line; discount one trailing leading when checking vertical fit.
                const CGFloat eff_h =
                    std::max<CGFloat>(suggested.height - font_leading,
                                      CTFontGetAscent(font) + CTFontGetDescent(font));
                const bool fits = (fit_range.length >= total_len) &&
                                  (suggested.width <= avail_w + 0.5) && (eff_h <= avail_h + 0.5);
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

            CFRange final_fit = CFRangeMake(0, 0);
            const CGSize final_sz = CTFramesetterSuggestFrameSizeWithConstraints(
                framesetter, CFRangeMake(0, static_cast<CFIndex>(attr_str.length)), nullptr,
                CGSizeMake(avail_w, std::max(avail_h, min_line_h) + 64.0), &final_fit);

            const uint32_t w = static_cast<uint32_t>(std::clamp<CGFloat>(
                std::ceil(std::max<CGFloat>(final_sz.width + kPad * 2.0, 12.0)), 12.0,
                static_cast<CGFloat>(std::min<uint32_t>(4096u, max_w))));
            const CGFloat draw_w = std::max<CGFloat>(1.0, static_cast<CGFloat>(w) - kPad * 2.0);
            const CGFloat layout_h = std::max<CGFloat>(final_sz.height, min_line_h) + 64.0;

            CGMutablePathRef layout_path = CGPathCreateMutable();
            CGPathAddRect(layout_path, nullptr, CGRectMake(0.0, 0.0, draw_w, layout_h));
            CTFrameRef frame = CTFramesetterCreateFrame(
                framesetter, CFRangeMake(0, static_cast<CFIndex>(attr_str.length)), layout_path,
                nullptr);
            CGPathRelease(layout_path);

            CGFloat tight_h = std::max<CGFloat>(final_sz.height, min_line_h);
            CGFloat bot_y = 0.0;
            bool have_tight_bounds = false;
            if (frame) {
                CFArrayRef lines = CTFrameGetLines(frame);
                const CFIndex n_lines = lines ? CFArrayGetCount(lines) : 0;
                if (n_lines > 0) {
                    std::vector<CGPoint> origins(static_cast<size_t>(n_lines));
                    CTFrameGetLineOrigins(frame, CFRangeMake(0, n_lines), origins.data());
                    CGFloat first_ascent = 0.0, first_descent = 0.0, first_leading = 0.0;
                    CTLineGetTypographicBounds(
                        static_cast<CTLineRef>(CFArrayGetValueAtIndex(lines, 0)), &first_ascent,
                        &first_descent, &first_leading);
                    CGFloat last_ascent = 0.0, last_descent = 0.0, last_leading = 0.0;
                    CTLineGetTypographicBounds(
                        static_cast<CTLineRef>(CFArrayGetValueAtIndex(lines, n_lines - 1)),
                        &last_ascent, &last_descent, &last_leading);
                    const CGFloat top_y = origins[0].y + first_ascent;
                    bot_y = origins[static_cast<size_t>(n_lines - 1)].y - last_descent;
                    if (top_y > bot_y + 0.5) {
                        tight_h = top_y - bot_y;
                        have_tight_bounds = true;
                    }
                }
            }

            const uint32_t h = static_cast<uint32_t>(std::clamp<CGFloat>(
                std::ceil(std::max<CGFloat>(tight_h + kPad * 2.0, 16.0)), 16.0,
                static_cast<CGFloat>(std::min<uint32_t>(2048u, max_h))));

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
                if (frame) {
                    if (have_tight_bounds) {
                        // Align top of first line's ascent to (h - kPad) and bottom of last
                        // line's descent to kPad, stripping trailing inter-line leading.
                        CGContextTranslateCTM(ctx, kPad, kPad - bot_y);
                    } else {
                        CGContextTranslateCTM(ctx, kPad,
                                              static_cast<CGFloat>(h) - kPad - layout_h);
                    }
                    CTFrameDraw(frame, ctx);
                }
                CGContextRelease(ctx);
            }
            if (frame) CFRelease(frame);
            if (use_rgba) {
                // Convert premultiplied RGBA8 output from CGBitmapContext into straight-alpha RGBA8.
                for (size_t i = 0; i < out_pixels.size(); i += 4u) {
                    const uint32_t a = out_pixels[i + 3u];
                    if (a == 0u) {
                        out_pixels[i + 0u] = 255u;
                        out_pixels[i + 1u] = 255u;
                        out_pixels[i + 2u] = 255u;
                    } else if (a < 255u) {
                        out_pixels[i + 0u] = static_cast<uint8_t>(
                            std::min<uint32_t>(255u, (out_pixels[i + 0u] * 255u + (a >> 1u)) / a));
                        out_pixels[i + 1u] = static_cast<uint8_t>(
                            std::min<uint32_t>(255u, (out_pixels[i + 1u] * 255u + (a >> 1u)) / a));
                        out_pixels[i + 2u] = static_cast<uint8_t>(
                            std::min<uint32_t>(255u, (out_pixels[i + 2u] * 255u + (a >> 1u)) / a));
                    }
                }
            } else {
                // Straight-alpha white RGBA8 with RGB=255 even at alpha=0 to avoid dark fringes.
                for (size_t i = 0; i < out_pixels.size(); i += 4u) {
                    out_pixels[i + 0u] = 255u;
                    out_pixels[i + 1u] = 255u;
                    out_pixels[i + 2u] = 255u;
                }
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
    }
};

PlatformMediaAdapter::PlatformMediaAdapter() : impl_(std::make_unique<Impl>()) {}
PlatformMediaAdapter::~PlatformMediaAdapter() = default;

size_t PlatformMediaAdapter::load_embedded_fonts(AssetDatabase& assets) {
    @autoreleasepool {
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
                auto fr = decode_font(pl_r.value(), sf->file.header.big_endian);
                if (!fr || fr.value().font_data.empty()) continue;
                impl_->register_font_bytes(fr.value());
            }
        }
        // Index StreamingAssets *font*.bundle files for lazy embedded TTF loading on demand.
        const fs::path sa_dir = fs::path(assets.data_dir()) / "StreamingAssets";
        std::error_code sa_ec;
        if (fs::is_directory(sa_dir, sa_ec)) {
            for (const auto& entry :
                 fs::recursive_directory_iterator(sa_dir, fs::directory_options::skip_permission_denied,
                                                  sa_ec)) {
                if (sa_ec || !entry.is_regular_file()) continue;
                const std::string fname = entry.path().filename().string();
                const std::string norm = normalize_font_key(fname);
                if (fname.ends_with(".bundle") && norm.find("font") != std::string::npos) {
                    impl_->pending_font_bundles.emplace_back(norm, entry.path().string());
                }
            }
        }
    }
    return impl_->owned_descs.size();
}

size_t PlatformMediaAdapter::registered_font_key_count() const noexcept {
    return impl_->by_key.size();
}

TextRasterizerOps PlatformMediaAdapter::make_text_ops() const {
    TextRasterizerOps ops{};
    const Impl* impl_ptr = impl_.get();
    ops.has_embedded_font = [impl_ptr](std::string_view norm_key) -> bool {
        const std::string key(norm_key);
        if (impl_ptr->by_key.contains(key)) return true;
        impl_ptr->try_load_matching_font_bundle(key);
        return impl_ptr->by_key.contains(key);
    };
    ops.measure = [impl_ptr](std::string_view clean_utf8, float px_size, float max_w,
                             std::string_view font_name, Vec2& out_size) -> bool {
        out_size = impl_ptr->measure(std::string(clean_utf8), px_size, max_w,
                                     std::string(font_name));
        return out_size.x > 0.0f && out_size.y > 0.0f;
    };
    ops.rasterize = [impl_ptr](std::string_view clean_utf8, float px_size, uint32_t max_w,
                               uint32_t max_h, int32_t horiz_align, std::string_view font_name,
                               std::vector<uint8_t>& out_rgba, uint32_t& out_w,
                               uint32_t& out_h) -> bool {
        return impl_ptr->rasterize(std::string(clean_utf8), px_size, max_w, max_h, horiz_align,
                                   std::string(font_name), out_rgba, out_w, out_h);
    };
    ops.rasterize_alpha = [impl_ptr](std::string_view clean_utf8,
                                     const std::vector<uint8_t>& char_alpha, float px_size,
                                     uint32_t max_w, uint32_t max_h, int32_t horiz_align,
                                     std::string_view font_name, std::vector<uint8_t>& out_rgba,
                                     uint32_t& out_w, uint32_t& out_h) -> bool {
        return impl_ptr->rasterize(std::string(clean_utf8), px_size, max_w, max_h, horiz_align,
                                   std::string(font_name), out_rgba, out_w, out_h, &char_alpha,
                                   nullptr);
    };
    ops.rasterize_rgba = [impl_ptr](std::string_view clean_utf8,
                                    const std::vector<uint8_t>& char_rgba, float px_size,
                                    uint32_t max_w, uint32_t max_h, int32_t horiz_align,
                                    std::string_view font_name, std::vector<uint8_t>& out_rgba,
                                    uint32_t& out_w, uint32_t& out_h) -> bool {
        return impl_ptr->rasterize(std::string(clean_utf8), px_size, max_w, max_h, horiz_align,
                                   std::string(font_name), out_rgba, out_w, out_h, nullptr,
                                   &char_rgba);
    };
    ops.rasterize_styled = [impl_ptr](std::string_view clean_utf8,
                                      const std::vector<uint8_t>* char_alpha,
                                      const std::vector<uint8_t>* char_rgba,
                                      const std::vector<float>* char_size_px, float px_size,
                                      uint32_t max_w, uint32_t max_h, int32_t horiz_align,
                                      std::string_view font_name, std::vector<uint8_t>& out_rgba,
                                      uint32_t& out_w, uint32_t& out_h) -> bool {
        return impl_ptr->rasterize(std::string(clean_utf8), px_size, max_w, max_h, horiz_align,
                                   std::string(font_name), out_rgba, out_w, out_h, char_alpha,
                                   char_rgba, char_size_px);
    };
    return ops;
}

int PlatformMediaAdapter::decode_image_rgba8(const uint8_t* raw_data, size_t raw_len,
                                             uint8_t* out_buf, int32_t out_len, int32_t stride,
                                             int32_t* out_w, int32_t* out_h) {
    if (!raw_data || raw_len == 0u) return 0;
#if defined(PROSCENIA_HAS_WEBP)
    // Bypass Apple ImageIO WebPReadPlugin (VP8L lossless WebP leaks W*H*4+176KB per decode in
    // DefaultPurgeableMallocZone on macOS 26.5) and decode directly via libwebp into out_buf.
    if (raw_len >= 12u && std::memcmp(raw_data, "RIFF", 4) == 0 &&
        std::memcmp(raw_data + 8, "WEBP", 4) == 0) {
        int ww = 0;
        int wh = 0;
        if (!WebPGetInfo(raw_data, raw_len, &ww, &wh) || ww <= 0 || wh <= 0 ||
            ww > 8192 || wh > 8192) {
            return 0;
        }
        if (out_w) *out_w = ww;
        if (out_h) *out_h = wh;
        if (!out_buf) return 1;
        const int64_t row_bytes = static_cast<int64_t>(ww) * 4;
        const int64_t abs_stride = stride >= 0 ? stride : -static_cast<int64_t>(stride);
        if (abs_stride < row_bytes || out_len <= 0) return 0;
        const size_t min_span =
            static_cast<size_t>(wh - 1) * static_cast<size_t>(abs_stride) +
            static_cast<size_t>(row_bytes);
        if (static_cast<size_t>(out_len) < min_span) return 0;
        if (stride > 0) {
            // Direct zero-copy decode for top-down positive stride.
            return WebPDecodeRGBAInto(raw_data, raw_len, out_buf, static_cast<size_t>(out_len),
                                      stride) != nullptr
                       ? 1
                       : 0;
        }
        // Negative stride (bottom-up destination): pass bottom row pointer via libwebp config.
        WebPDecoderConfig cfg;
        if (!WebPInitDecoderConfig(&cfg)) return 0;
        cfg.output.colorspace = MODE_RGBA;
        cfg.output.is_external_memory = 1;
        cfg.output.u.RGBA.rgba = out_buf + static_cast<int64_t>(wh - 1) * stride;
        cfg.output.u.RGBA.stride = stride;
        cfg.output.u.RGBA.size = static_cast<size_t>(out_len);
        const VP8StatusCode st = WebPDecode(raw_data, raw_len, &cfg);
        WebPFreeDecBuffer(&cfg.output);
        return (st == VP8_STATUS_OK) ? 1 : 0;
    }
#endif
    @autoreleasepool {
        CFDataRef cf_data = CFDataCreateWithBytesNoCopy(
            kCFAllocatorDefault, raw_data, static_cast<CFIndex>(raw_len), kCFAllocatorNull);
        if (!cf_data) return 0;
        NSDictionary* opts = @{
            (__bridge NSString*)kCGImageSourceShouldCache: @NO,
            (__bridge NSString*)kCGImageSourceShouldCacheImmediately: @NO,
        };
        CGImageSourceRef src =
            CGImageSourceCreateWithData(cf_data, (__bridge CFDictionaryRef)opts);
        CFRelease(cf_data);
        if (!src) return 0;
        CGImageRef cg = CGImageSourceCreateImageAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
        CFRelease(src);
        if (!cg) return 0;
        const size_t w = CGImageGetWidth(cg);
        const size_t h = CGImageGetHeight(cg);
        if (w == 0u || h == 0u || w > 8192u || h > 8192u) {
            CGImageRelease(cg);
            return 0;
        }
        if (out_w) *out_w = static_cast<int32_t>(w);
        if (out_h) *out_h = static_cast<int32_t>(h);
        if (!out_buf) {
            CGImageRelease(cg);
            return 1;
        }
        const int64_t row_bytes = static_cast<int64_t>(w) * 4;
        const int64_t abs_stride = stride >= 0 ? stride : -static_cast<int64_t>(stride);
        if (abs_stride < row_bytes || out_len <= 0) {
            CGImageRelease(cg);
            return 0;
        }
        std::vector<uint8_t> tmp(w * h * 4u, 0u);
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = CGBitmapContextCreate(
            tmp.data(), w, h, 8, w * 4u, cs,
            static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast) | kCGBitmapByteOrder32Big);
        CGColorSpaceRelease(cs);
        if (!ctx) {
            CGImageRelease(cg);
            return 0;
        }
        CGContextDrawImage(ctx, CGRectMake(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h)),
                           cg);
        CGContextRelease(ctx);
        CGImageRelease(cg);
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
}

} // namespace proscenia
