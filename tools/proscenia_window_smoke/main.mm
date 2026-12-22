#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <QuartzCore/CAMetalLayer.h>

#include "proscenia/assets/asset_database.hpp"
#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/assets/player_probe.hpp"
#include "proscenia/render/metal_render_backend.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

@interface ProsceniaMetalView : NSView
@property (nonatomic, strong) CAMetalLayer* metalLayer;
@end

@implementation ProsceniaMetalView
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

int parse_int_flag(std::string_view arg, std::string_view prefix, int fallback) {
    if (!arg.starts_with(prefix)) return fallback;
    const std::string val(arg.substr(prefix.size()));
    return std::max(1, std::atoi(val.c_str()));
}

} // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        if (argc < 2) {
            std::fprintf(stderr,
                         "Usage: proscenia_window_smoke <unity-game-dir> [--asset=resources.assets] "
                         "[--texture=<substr>] [--frames=12]\n");
            return 2;
        }
        const std::string game_dir = argv[1];
        std::string asset_file = "resources.assets";
        std::string texture_filter;
        int max_frames = 120;

        for (int i = 2; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg.starts_with("--asset=")) {
                asset_file = std::string(arg.substr(8));
            } else if (arg.starts_with("--texture=")) {
                texture_filter = std::string(arg.substr(10));
            } else if (arg.starts_with("--frames=")) {
                max_frames = parse_int_flag(arg, "--frames=", 120);
            }
        }

        auto probe_r = proscenia::probe_player_directory(game_dir);
        if (!probe_r) {
            std::fprintf(stderr, "error: %s\n", probe_r.error().message.c_str());
            return 1;
        }
        proscenia::AssetDatabase db(probe_r.value().data_dir_path);
        auto sf_r = db.load_file(asset_file);
        if (!sf_r) {
            std::fprintf(stderr, "error: %s\n", sf_r.error().message.c_str());
            return 1;
        }
        const auto& sf = *sf_r.value();

        proscenia::DecodedImageRgba8 img;
        std::string chosen_name;
        int32_t chosen_fmt = 0;
        uint64_t best_area = 0;

        for (const auto& obj : sf.file.objects) {
            if (obj.class_id != 28) continue;
            auto payload_r = sf.file.object_payload(sf.raw_bytes, obj);
            if (!payload_r) continue;
            auto meta_r = proscenia::decode_texture2d_meta(payload_r.value(), sf.file.unity_version,
                                                        sf.file.header.big_endian);
            if (!meta_r) continue;
            const auto& meta = meta_r.value();
            if (meta.width < 64 || meta.height < 64 || meta.width > 4096 || meta.height > 4096) {
                continue;
            }
            if (!texture_filter.empty() && meta.name.find(texture_filter) == std::string::npos) {
                continue;
            }
            const uint64_t area = static_cast<uint64_t>(meta.width) * static_cast<uint64_t>(meta.height);
            if (texture_filter.empty() && area <= best_area) {
                continue;
            }
            auto dec_r = db.decode_texture_rgba8(sf, meta, payload_r.value());
            if (!dec_r) continue;
            img = std::move(dec_r.value());
            chosen_name = meta.name;
            chosen_fmt = meta.texture_format;
            best_area = area;
            if (!texture_filter.empty()) break;
        }
        if (img.pixels.empty()) {
            std::fprintf(stderr, "error: no decodable Texture2D matched in %s\n",
                         asset_file.c_str());
            return 1;
        }

        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

        constexpr uint32_t kWinW = 960;
        constexpr uint32_t kWinH = 540;
        const NSRect frame = NSMakeRect(120, 120, static_cast<CGFloat>(kWinW),
                                        static_cast<CGFloat>(kWinH));
        NSWindow* window = [[NSWindow alloc]
            initWithContentRect:frame
                      styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                 NSWindowStyleMaskResizable)
                        backing:NSBackingStoreBuffered
                          defer:NO];
        window.title = [NSString stringWithFormat:@"Proscenia Metal Window — %s", chosen_name.c_str()];

        ProsceniaMetalView* view = [[ProsceniaMetalView alloc] initWithFrame:NSMakeRect(0, 0, kWinW, kWinH)];
        window.contentView = view;
        [window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];

        const CGFloat scale = view.metalLayer.contentsScale > 0.0 ? view.metalLayer.contentsScale : 1.0;
        const uint32_t fb_w = static_cast<uint32_t>(static_cast<CGFloat>(kWinW) * scale);
        const uint32_t fb_h = static_cast<uint32_t>(static_cast<CGFloat>(kWinH) * scale);

        proscenia::MetalRenderBackend metal;
        if (auto r = metal.initialize(fb_w, fb_h); !r) {
            std::fprintf(stderr, "error: Metal init: %s\n", r.error().message.c_str());
            return 1;
        }
        if (auto r = metal.attach_native_layer((__bridge void*)view.metalLayer); !r) {
            std::fprintf(stderr, "error: attach_native_layer: %s\n", r.error().message.c_str());
            return 1;
        }
        auto tex_r = metal.create_texture_rgba8(img.width, img.height, img.pixels);
        if (!tex_r) {
            std::fprintf(stderr, "error: Metal upload: %s\n", tex_r.error().message.c_str());
            return 1;
        }

        const auto t0 = std::chrono::steady_clock::now();
        int rendered = 0;
        while (rendered < max_frames && window.visible) {
            @autoreleasepool {
                NSEvent* ev = nil;
                while ((ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                                untilDate:nil
                                                   inMode:NSDefaultRunLoopMode
                                                  dequeue:YES]) != nil) {
                    [NSApp sendEvent:ev];
                }
                const NSSize bsz = view.bounds.size;
                const uint32_t cur_w =
                    static_cast<uint32_t>(std::max<CGFloat>(1.0, bsz.width * scale));
                const uint32_t cur_h =
                    static_cast<uint32_t>(std::max<CGFloat>(1.0, bsz.height * scale));
                metal.resize(cur_w, cur_h);

                // Aspect-fit the decoded texture inside the viewport.
                const float vw = static_cast<float>(cur_w);
                const float vh = static_cast<float>(cur_h);
                const float src_aspect = static_cast<float>(img.width) / static_cast<float>(img.height);
                const float dst_aspect = vw / vh;
                float qw = vw, qh = vh, qx = 0.0f, qy = 0.0f;
                if (src_aspect > dst_aspect) {
                    qh = vw / src_aspect;
                    qy = (vh - qh) * 0.5f;
                } else {
                    qw = vh * src_aspect;
                    qx = (vw - qw) * 0.5f;
                }

                metal.begin_frame(proscenia::FrameClearParams{{0.06f, 0.07f, 0.11f, 1.0f}, true, true});
                metal.draw_quad(proscenia::QuadDrawCmd{
                    tex_r.value(),
                    proscenia::Rect{qx, qy, qw, qh},
                    proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f},
                    proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f},
                });
                // Translucent UI overlay bar verifying alpha blending on CAMetalLayer.
                const float bar_h = vh * 0.16f;
                metal.draw_quad(proscenia::QuadDrawCmd{
                    proscenia::kNullTextureHandle,
                    proscenia::Rect{vw * 0.05f, vh - bar_h - vh * 0.04f, vw * 0.90f, bar_h},
                    proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f},
                    proscenia::Color{0.05f, 0.06f, 0.10f, 0.72f},
                });
                metal.end_frame();
                ++rendered;
            }
        }
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();
        std::printf("window_smoke texture=\"%s\" fmt=%s (%d) src=%ux%u fb=%ux%u "
                    "frames=%d drawables=%llu elapsed_ms=%lld\n",
                    chosen_name.c_str(), proscenia::texture_format_name(chosen_fmt), chosen_fmt,
                    img.width, img.height, fb_w, fb_h, rendered,
                    static_cast<unsigned long long>(metal.presented_drawables()),
                    static_cast<long long>(elapsed_ms));

        const bool ok = metal.presented_drawables() > 0;
        metal.destroy_texture(tex_r.value());
        metal.shutdown();
        [window close];
        return ok ? 0 : 1;
    }
}
