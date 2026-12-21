#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <QuartzCore/CAMetalLayer.h>

#include "leanclr_backend.h"
#include "unitas/assets/asset_database.hpp"
#include "unitas/assets/binary_reader.hpp"
#include "unitas/assets/boot_manifests.hpp"
#include "unitas/assets/fsb5.hpp"
#include "unitas/assets/fsb5_vorbis_ogg.hpp"
#include "unitas/assets/object_decoders.hpp"
#include "unitas/assets/player_probe.hpp"
#include "unitas/engine/runtime.hpp"
#include "unitas/engine/ui_layout.hpp"
#include "unitas/engine/unity_object_bridge.hpp"
#include "unitas/render/metal_render_backend.hpp"

#if defined(UNITAS_HAS_AVAUDIO)
#include "unitas/audio/av_audio_backend.hpp"
#endif

#if defined(UNITAS_HAS_STB_VORBIS)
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
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;

@interface UnitasPlayerView : NSView
@property (nonatomic, strong) CAMetalLayer* metalLayer;
@end

@implementation UnitasPlayerView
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
    int32_t w = 0;
    int32_t h = 0;
    std::string name;
};

struct GpuTextureEntry {
    unitas::TextureHandle handle = unitas::kNullTextureHandle;
    uint32_t width = 0;
    uint32_t height = 0;
    std::string name;
    int64_t last_frame = 0;
};

struct TextTextureEntry {
    unitas::TextureHandle handle = unitas::kNullTextureHandle;
    uint32_t width = 0;
    uint32_t height = 0;
};

struct HitButton {
    const unitas::NativeAssetObject* comp = nullptr;
    unitas::Rect rect;
    std::string name;
};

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
float quat_to_screen_rotation_rad(const unitas::Quat& q) noexcept {
    const float siny_cosp = 2.0f * (q.w * q.z + q.x * q.y);
    const float cosy_cosp = 1.0f - 2.0f * (q.y * q.y + q.z * q.z);
    return -std::atan2(siny_cosp, cosy_cosp);
}

// Maps Unity/TMP text alignment enum into CoreText CTTextAlignment.
CTTextAlignment map_text_alignment(int32_t unity_align, bool is_tmp) noexcept {
    if (unity_align < 0) return kCTTextAlignmentCenter;
    if (is_tmp) {
        // TMP TextAlignmentOptions horizontal bits: 1=Left, 2=Center, 4=Right, 8=Justified.
        const int32_t h = unity_align & 0xFF;
        if (h == 1) return kCTTextAlignmentLeft;
        if (h == 4) return kCTTextAlignmentRight;
        if (h == 8) return kCTTextAlignmentJustified;
        return kCTTextAlignmentCenter;
    }
    // UGUI TextAnchor 0..8: col = align % 3 (0=L, 1=C, 2=R).
    const int32_t col = std::clamp(unity_align % 3, 0, 2);
    if (col == 0) return kCTTextAlignmentLeft;
    if (col == 2) return kCTTextAlignmentRight;
    return kCTTextAlignmentCenter;
}

// Rasterizes UTF-8 text (Latin + CJK fallback via CoreText system UI font) to white RGBA8.
// Callers tint the quad with the desired RGB/alpha color so animations reuse cached textures.
bool rasterize_text_rgba8(const std::string& utf8, float px_size, uint32_t max_w, uint32_t max_h,
                          CTTextAlignment align, std::vector<uint8_t>& out_pixels,
                          uint32_t& out_w, uint32_t& out_h) {
    if (utf8.empty()) return false;
    NSString* ns = [[NSString alloc] initWithBytes:utf8.data()
                                            length:utf8.size()
                                          encoding:NSUTF8StringEncoding];
    if (!ns || ns.length == 0) return false;

    const CGFloat font_px = static_cast<CGFloat>(std::clamp(px_size, 10.0f, 160.0f));
    CTFontRef font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, font_px, NULL);
    if (!font) {
        font = CTFontCreateWithName(CFSTR("Helvetica"), font_px, NULL);
    }
    if (!font) return false;

    CTTextAlignment ct_align = align;
    CTParagraphStyleSetting ps_setting{
        kCTParagraphStyleSpecifierAlignment, sizeof(ct_align), &ct_align};
    CTParagraphStyleRef pstyle = CTParagraphStyleCreate(&ps_setting, 1);

    const CGColorRef white = CGColorCreateGenericRGB(1.0, 1.0, 1.0, 1.0);
    NSDictionary* attrs = @{
        (__bridge NSString*)kCTFontAttributeName: (__bridge id)font,
        (__bridge NSString*)kCTForegroundColorAttributeName: (__bridge id)white,
        (__bridge NSString*)kCTParagraphStyleAttributeName: (__bridge id)pstyle,
    };
    NSAttributedString* attr_str = [[NSAttributedString alloc] initWithString:ns attributes:attrs];
    CTFramesetterRef framesetter =
        CTFramesetterCreateWithAttributedString((__bridge CFAttributedStringRef)attr_str);

    const CGFloat limit_w = static_cast<CGFloat>(std::max<uint32_t>(16u, max_w));
    const CGFloat limit_h = static_cast<CGFloat>(std::max<uint32_t>(16u, max_h));
    CFRange fit_range = CFRangeMake(0, 0);
    const CGSize suggested = CTFramesetterSuggestFrameSizeWithConstraints(
        framesetter, CFRangeMake(0, static_cast<CFIndex>(attr_str.length)), NULL,
        CGSizeMake(limit_w, limit_h), &fit_range);

    const uint32_t w = static_cast<uint32_t>(
        std::clamp<CGFloat>(std::ceil(std::max<CGFloat>(suggested.width + 6.0, 8.0)), 8.0,
                            static_cast<CGFloat>(std::min<uint32_t>(2048u, max_w + 8u))));
    const uint32_t h = static_cast<uint32_t>(
        std::clamp<CGFloat>(std::ceil(std::max<CGFloat>(suggested.height + 6.0, font_px + 4.0)),
                            8.0, static_cast<CGFloat>(std::min<uint32_t>(1024u, max_h + 8u))));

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
        CGMutablePathRef path = CGPathCreateMutable();
        CGPathAddRect(path, NULL, CGRectMake(2.0, 2.0, static_cast<CGFloat>(w - 4u),
                                             static_cast<CGFloat>(h - 4u)));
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

#if defined(UNITAS_HAS_AVAUDIO) && defined(UNITAS_HAS_STB_VORBIS)
std::unordered_map<uint32_t, std::vector<uint8_t>> load_vorbis_headers(const std::string& dir) {
    std::unordered_map<uint32_t, std::vector<uint8_t>> out;
    if (dir.empty()) return out;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return out;
    for (const auto& ent : fs::directory_iterator(dir, ec)) {
        if (!ent.is_regular_file() || ent.path().extension() != ".bin") continue;
        const std::string stem = ent.path().stem().string();
        const uint32_t crc = static_cast<uint32_t>(std::strtoul(stem.c_str(), nullptr, 16));
        if (auto hr = unitas::read_file_bytes(ent.path().string(), 1024u * 1024u); hr) {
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
                         "Usage: unitas_player <unity-game-dir> <bcl_dir> "
                         "[--frames=N] [--silent] [--skip-splash] [--min-loading-ms=N] "
                         "[--vorbis-headers=<dir>] [--width=1280] [--height=720]\n");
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

        auto probe_r = unitas::probe_player_directory(game_dir);
        if (!probe_r) {
            std::fprintf(stderr, "error: probe failed: %s\n", probe_r.error().message.c_str());
            return 1;
        }
        const std::string data_dir = probe_r.value().data_dir_path;
        const std::string managed_dir = (fs::path(data_dir) / "Managed").string();
        const AppInfo app_info =
            read_app_info(data_dir, fs::path(game_dir).filename().string());

        // 1. Initialize script backend (strict no-JIT via C11 ABI).
        unitas_script_host_t* host = nullptr;
        char err_buf[2048] = {};
        unitas_error_buf_t err{err_buf, sizeof(err_buf)};
        const auto* desc = unitas_leanclr_backend_descriptor();
        if (desc->create_host(&host, &err) != UNITAS_SCRIPT_OK) {
            std::fprintf(stderr, "error: create_host failed: %s\n", err_buf);
            return 1;
        }
        unitas::Runtime runtime(host);
        unitas::RuntimeConfig cfg{};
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
        unitas::AssetDatabase assets(data_dir);
        if (auto gi = assets.load_global_indices(); gi) {
            std::printf("[ASSETS] product=\"%s\" ResourceManager entries=%zu unity=%s\n",
                        app_info.product.c_str(), assets.resource_entry_count(),
                        probe_r.value().unity_version.raw.c_str());
        } else {
            std::printf("[ASSETS] load_global_indices skipped: %s\n", gi.error().message.c_str());
        }

        auto load_asm = [&](const std::string& name) -> unitas_vm_assembly_t {
            unitas_vm_assembly_t h = UNITAS_VM_HANDLE_NULL;
            err_buf[0] = '\0';
            if (host->vtable->load_assembly_bytes(host, name.c_str(), nullptr, 0, &h, &err) ==
                UNITAS_SCRIPT_OK) {
                runtime.register_loaded_assembly(name, h);
                return h;
            }
            return UNITAS_VM_HANDLE_NULL;
        };
        const unitas_vm_assembly_t asm_core = load_asm("UnityEngine.CoreModule");
        const unitas_vm_assembly_t asm_mscorlib = load_asm("mscorlib");

        unitas::UnityObjectBridge obj_bridge;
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
        const std::string title_str = app_info.product + " — Unitas Player";
        window.title = [NSString stringWithUTF8String:title_str.c_str()];

        UnitasPlayerView* view =
            [[UnitasPlayerView alloc] initWithFrame:NSMakeRect(0, 0, win_w, win_h)];
        window.contentView = view;
        [window makeKeyAndOrderFront:nil];
        if (max_frames == 0) {
            [NSApp activateIgnoringOtherApps:YES];
        }

        const CGFloat scale =
            view.metalLayer.contentsScale > 0.0 ? view.metalLayer.contentsScale : 1.0;
        const uint32_t fb_w = static_cast<uint32_t>(static_cast<CGFloat>(win_w) * scale);
        const uint32_t fb_h = static_cast<uint32_t>(static_cast<CGFloat>(win_h) * scale);

        unitas::MetalRenderBackend metal;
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
#if defined(UNITAS_HAS_AVAUDIO)
        unitas::AVAudioEngineBackend audio;
        bool audio_ready = false;
        if (auto ar = audio.initialize(); ar) {
            audio_ready = true;
            std::printf("[AUDIO] AVAudioEngine ready (silent=%d)\n", silent ? 1 : 0);
        } else {
            std::printf("[AUDIO] init skipped: %s\n", ar.error().message.c_str());
        }
#endif
#if defined(UNITAS_HAS_AVAUDIO) && defined(UNITAS_HAS_STB_VORBIS)
        const auto setup_headers = load_vorbis_headers(vorbis_dir);
        std::printf("[AUDIO] loaded vorbis setup headers=%zu\n", setup_headers.size());
#endif

        // 5. Hook texture binding and audio callbacks (cleanly decoupled from engine internals).
        std::vector<BoundTexRequest> tex_queue;
        uint64_t tex_bound_events = 0;
        uint64_t tex_uploaded = 0;
        std::unordered_map<std::string, GpuTextureEntry> gpu_textures;
        std::unordered_set<std::string> failed_textures;
        std::unordered_map<std::string, TextTextureEntry> text_textures;
        std::string active_bg_key;

        obj_bridge.set_texture_bound_callback(
            [&](const unitas::NativeAssetObject& mat, int32_t name_id,
                const unitas::NativeAssetObject& tex) {
                ++tex_bound_events;
                tex_queue.push_back(BoundTexRequest{
                    tex.file_key, tex.path_id, name_id, mat.instance_id, tex.rt_width,
                    tex.rt_height, tex.name_utf8});
            });

        uint64_t audio_play_events = 0;
        uint64_t audio_voices_started = 0;
        int32_t last_bgm_source_id = 0;

        obj_bridge.set_audio_play_callback(
            [&](const unitas::NativeAssetObject& src, const unitas::NativeAssetObject& clip,
                bool loop, float volume, bool one_shot) {
                ++audio_play_events;
                std::printf("[AUDIO] play clip=\"%s\" (%s#%lld) len=%.2fs %dHz %dch "
                            "loop=%d vol=%.2f one_shot=%d\n",
                            clip.name_utf8.c_str(), clip.file_key.c_str(),
                            static_cast<long long>(clip.path_id), clip.audio_length,
                            clip.audio_frequency, clip.audio_channels, loop ? 1 : 0, volume,
                            one_shot ? 1 : 0);
#if defined(UNITAS_HAS_AVAUDIO) && defined(UNITAS_HAS_STB_VORBIS)
                if (!audio_ready || clip.file_key.empty() || clip.path_id == 0) return;
                auto sf_r = assets.load_file(clip.file_key);
                if (!sf_r) return;
                auto ref_r = assets.find_object(*sf_r.value(), clip.path_id);
                if (!ref_r) return;
                auto meta_r = unitas::decode_audio_clip_meta(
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
                auto bank_r = unitas::Fsb5Bank::parse(slice_r.value());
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
                auto ogg_r = unitas::rebuild_fsb5_vorbis_to_ogg(sample, payload, hit->second);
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
                    last_bgm_source_id = src.instance_id;
                }
                unitas::PcmAudioBuffer buf{};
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

        obj_bridge.set_audio_stop_callback([&](const unitas::NativeAssetObject& src) {
            if (src.instance_id != 0 && src.instance_id == last_bgm_source_id) {
#if defined(UNITAS_HAS_AVAUDIO)
                if (audio_ready) audio.stop_all();
#endif
                last_bgm_source_id = 0;
                std::printf("[AUDIO] stopped bgm source=%d\n", src.instance_id);
            }
        });

        // 6. Wire generic UnityEngine.UnitySynchronizationContext, Awaitable, and Thread.Sleep.
        unitas_vm_class_t cls_sync = 0, cls_aw = 0, cls_thread = 0;
        unitas_vm_method_t m_sync_init = 0, m_sync_exec = 0;
        unitas_vm_method_t m_aw_upd = 0, m_aw_eof = 0;
        unitas_vm_method_t m_sleep = 0;

        if (host->vtable->find_class(host, asm_core, "UnityEngine", "UnitySynchronizationContext",
                                     &cls_sync) == UNITAS_SCRIPT_OK) {
            if (host->vtable->find_method(host, cls_sync, "InitializeSynchronizationContext", 0u,
                                          &m_sync_init) == UNITAS_SCRIPT_OK) {
                (void)host->vtable->invoke_method(host, m_sync_init, UNITAS_VM_HANDLE_NULL, 0u,
                                                  nullptr, nullptr, &err);
            }
            (void)host->vtable->find_method(host, cls_sync, "ExecuteTasks", 0u, &m_sync_exec);
        }
        {
            unitas_vm_class_t cls_sc = 0;
            unitas_vm_method_t m_cur = 0, m_set_sc = 0;
            if (host->vtable->find_class(host, asm_mscorlib, "System.Threading",
                                         "SynchronizationContext", &cls_sc) == UNITAS_SCRIPT_OK &&
                host->vtable->find_method(host, cls_sc, "get_Current", 0u, &m_cur) ==
                    UNITAS_SCRIPT_OK &&
                host->vtable->find_class(host, asm_core, "UnityEngine", "Awaitable", &cls_aw) ==
                    UNITAS_SCRIPT_OK) {
                (void)host->vtable->find_method(host, cls_aw, "OnUpdate", 0u, &m_aw_upd);
                (void)host->vtable->find_method(host, cls_aw, "OnEndOfFrame", 0u, &m_aw_eof);
                if (host->vtable->find_method(host, cls_aw, "SetSynchronizationContext", 1u,
                                              &m_set_sc) == UNITAS_SCRIPT_OK) {
                    unitas_value_t cur_sc{};
                    if (host->vtable->invoke_method(host, m_cur, UNITAS_VM_HANDLE_NULL, 0u, nullptr,
                                                    &cur_sc, &err) == UNITAS_SCRIPT_OK &&
                        cur_sc.as.obj != UNITAS_VM_HANDLE_NULL) {
                        (void)host->vtable->invoke_method(host, m_set_sc, UNITAS_VM_HANDLE_NULL, 1u,
                                                          &cur_sc, nullptr, &err);
                    }
                }
            }
        }
        if (host->vtable->find_class(host, asm_mscorlib, "System.Threading", "Thread",
                                     &cls_thread) == UNITAS_SCRIPT_OK) {
            (void)host->vtable->find_method(host, cls_thread, "Sleep", 1u, &m_sleep);
        }

        // 7. Generic manifest-driven Unity player boot (RuntimeInitializeOnLoads.json + level0).
        std::vector<unitas::RuntimeInitEntry> init_entries;
        const std::string init_json_path =
            (fs::path(data_dir) / "RuntimeInitializeOnLoads.json").string();
        if (auto ri = unitas::load_runtime_initialize_on_loads(init_json_path); ri) {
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
        auto run_init_phase = [&](unitas::RuntimeInitLoadType phase) {
            if (init_entries.empty()) return;
            auto r = runtime.dispatch_runtime_init_phase(init_entries, phase,
                                                         /*continue_on_error=*/true);
            if (r) {
                init_invoked_total += r.value();
                std::printf("[BOOT] phase=%s invoked=%zu\n",
                            unitas::runtime_init_load_type_name(static_cast<int32_t>(phase)),
                            r.value());
            }
        };

        run_init_phase(unitas::RuntimeInitLoadType::SubsystemRegistration);
        run_init_phase(unitas::RuntimeInitLoadType::AfterAssembliesLoaded);
        run_init_phase(unitas::RuntimeInitLoadType::BeforeSplashScreen);
        const size_t scene_gos = obj_bridge.materialize_scene(host, "level0");
        std::printf("[BOOT] level0 materialized GameObjects=%zu\n", scene_gos);
        run_init_phase(unitas::RuntimeInitLoadType::BeforeSceneLoad);
        (void)runtime.step_frame(1.0f / 60.0f);
        obj_bridge.awaken_instantiated_behaviours(host);
        run_init_phase(unitas::RuntimeInitLoadType::AfterSceneLoad);
        obj_bridge.awaken_instantiated_behaviours(host);

        // Text texture cache helper (CoreText -> Metal RGBA8).
        auto get_or_create_text_tex = [&](const std::string& raw_text, float px_size,
                                          uint32_t max_w, uint32_t max_h,
                                          CTTextAlignment align) -> const TextTextureEntry* {
            const std::string clean = strip_rich_text_tags(raw_text);
            if (clean.empty()) return nullptr;
            const uint32_t bucket_px = static_cast<uint32_t>(std::clamp(std::round(px_size), 10.0f, 160.0f));
            const uint32_t bucket_w = std::max<uint32_t>(32u, (max_w + 15u) & ~15u);
            const uint32_t bucket_h = std::max<uint32_t>(24u, (max_h + 15u) & ~15u);
            const std::string key = std::to_string(bucket_px) + ":" +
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
            if (!rasterize_text_rgba8(clean, static_cast<float>(bucket_px), bucket_w, bucket_h,
                                      align, pixels, tw, th)) {
                return nullptr;
            }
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
        std::vector<HitButton> hit_buttons;
        uint64_t button_clicks = 0;
        size_t last_ui_quads = 0;
        size_t last_ui_texts = 0;
        size_t last_buttons = 0;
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
                        case NSEventTypeRightMouseDragged:
                            (void)update_mouse_coords(ev);
                            break;
                        case NSEventTypeLeftMouseDown: {
                            const auto [mx, my_top] = update_mouse_coords(ev);
                            obj_bridge.set_mouse_button(0, true);
                            if (splash_active) {
                                splash_active = false;
                            } else {
                                for (auto it = hit_buttons.rbegin(); it != hit_buttons.rend();
                                     ++it) {
                                    const auto& rc = it->rect;
                                    if (mx >= rc.x && mx <= rc.x + rc.width &&
                                        my_top >= rc.y && my_top <= rc.y + rc.height) {
                                        err_buf[0] = '\0';
                                        const bool ok = obj_bridge.invoke_button_click(
                                            host, it->comp, &err);
                                        ++button_clicks;
                                        std::printf("[UI] Button.onClick name=\"%s\" ok=%d %s\n",
                                                    it->name.c_str(), ok ? 1 : 0, err_buf);
                                        break;
                                    }
                                }
                            }
                            break;
                        }
                        case NSEventTypeLeftMouseUp:
                            (void)update_mouse_coords(ev);
                            obj_bridge.set_mouse_button(0, false);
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

                // Release LeanCLR cooperative execution lock briefly so ThreadPool async IO runs.
                if (m_sleep != 0 && frame_idx < 30) {
                    unitas_value_t ms_arg{};
                    ms_arg.kind = UNITAS_VAL_I32;
                    ms_arg.as.i32 = (frame_idx < 10) ? 5 : 2;
                    (void)host->vtable->invoke_method(host, m_sleep, UNITAS_VM_HANDLE_NULL, 1u,
                                                      &ms_arg, nullptr, &err);
                }

                (void)runtime.step_frame(dt);
                obj_bridge.pump_async_operations(host);
                obj_bridge.awaken_instantiated_behaviours(host);
                obj_bridge.tick_behaviour_update(host);
                obj_bridge.tick_coroutines(host);
                static int async_pump_errs = 0;
                if (m_aw_upd != 0) {
                    err_buf[0] = '\0';
                    if (host->vtable->invoke_method(host, m_aw_upd, UNITAS_VM_HANDLE_NULL, 0u,
                                                    nullptr, nullptr, &err) != UNITAS_SCRIPT_OK &&
                        async_pump_errs++ < 5) {
                        std::printf("[AW_UPD] err=%s\n", err_buf);
                    }
                }
                if (m_aw_eof != 0) {
                    err_buf[0] = '\0';
                    if (host->vtable->invoke_method(host, m_aw_eof, UNITAS_VM_HANDLE_NULL, 0u,
                                                    nullptr, nullptr, &err) != UNITAS_SCRIPT_OK &&
                        async_pump_errs++ < 5) {
                        std::printf("[AW_EOF] err=%s\n", err_buf);
                    }
                }
                if (m_sync_exec != 0) {
                    err_buf[0] = '\0';
                    if (host->vtable->invoke_method(host, m_sync_exec, UNITAS_VM_HANDLE_NULL, 0u,
                                                    nullptr, nullptr, &err) != UNITAS_SCRIPT_OK &&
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
                        failed_textures.insert(key);
                        return nullptr;
                    }
                    auto ref_r = assets.find_object(*sf_r.value(), pid);
                    if (!ref_r) {
                        failed_textures.insert(key);
                        return nullptr;
                    }
                    auto meta_r = unitas::decode_texture2d_meta(
                        ref_r.value().payload, sf_r.value()->file.unity_version,
                        sf_r.value()->file.header.big_endian);
                    if (!meta_r || meta_r.value().width < 4 || meta_r.value().height < 4 ||
                        meta_r.value().width > 4096 || meta_r.value().height > 4096) {
                        failed_textures.insert(key);
                        return nullptr;
                    }
                    auto dec_r = assets.decode_texture_rgba8(*sf_r.value(), meta_r.value(),
                                                             ref_r.value().payload);
                    if (!dec_r) {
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
                                unitas::texture_format_name(meta_r.value().texture_format),
                                name_id, frame_idx);
                    return &it->second;
                };

                for (const auto& req : tex_queue) {
                    const auto* entry = ensure_gpu_texture(req.file_key, req.path_id, req.name_id);
                    if (entry && entry->width >= 640u && entry->height >= 480u) {
                        active_bg_key = req.file_key + "#" + std::to_string(req.path_id);
                    } else if (entry && active_bg_key.empty() && entry->width >= 256u &&
                               entry->height >= 256u) {
                        active_bg_key = req.file_key + "#" + std::to_string(req.path_id);
                    }
                }
                tex_queue.clear();

#if defined(UNITAS_HAS_AVAUDIO)
                if (audio_ready) audio.update(dt);
#endif

                metal.resize(cur_w, cur_h);
                metal.begin_frame(
                    unitas::FrameClearParams{{0.05f, 0.06f, 0.10f, 1.0f}, true, true});

                hit_buttons.clear();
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
                        metal.draw_quad(unitas::QuadDrawCmd{
                            te->handle,
                            unitas::Rect{(vw - tw) * 0.5f, vh * 0.42f - th * 0.5f, tw, th},
                            unitas::Rect{0.0f, 0.0f, 1.0f, 1.0f},
                            unitas::Color{0.96f, 0.97f, 1.0f, alpha},
                        });
                    }
                    const float sub_px = std::clamp(vh * 0.032f, 14.0f, 28.0f);
                    if (const auto* se = get_or_create_text_tex(
                            "Powered by Unitas", sub_px, static_cast<uint32_t>(vw * 0.6f),
                            static_cast<uint32_t>(vh * 0.12f), kCTTextAlignmentCenter)) {
                        const float sw = static_cast<float>(se->width);
                        const float sh = static_cast<float>(se->height);
                        metal.draw_quad(unitas::QuadDrawCmd{
                            se->handle,
                            unitas::Rect{(vw - sw) * 0.5f, vh * 0.54f - sh * 0.5f, sw, sh},
                            unitas::Rect{0.0f, 0.0f, 1.0f, 1.0f},
                            unitas::Color{0.62f, 0.72f, 0.92f, alpha * 0.9f},
                        });
                    }
                } else {
                    if (!active_bg_key.empty()) {
                        const auto& tex = gpu_textures.at(active_bg_key);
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
                        metal.draw_quad(unitas::QuadDrawCmd{
                            tex.handle,
                            unitas::Rect{qx, qy, qw, qh},
                            unitas::Rect{0.0f, 0.0f, 1.0f, 1.0f},
                            unitas::Color{1.0f, 1.0f, 1.0f, 1.0f},
                        });
                    }

                    // World-space 2D SpriteRenderer pass (class_id == 212) projected through the
                    // highest-depth active orthographic Camera (default orthoSize=5.0).
                    {
                        float cam_x = 0.0f, cam_y = 0.0f, ortho_size = 5.0f;
                        bool found_cam = false;
                        float best_depth = -1e9f;
                        auto world_trs = [](const unitas::NativeAssetObject* go, float& wx,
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
                            const unitas::NativeAssetObject* sr = nullptr;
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
                                const auto* te = ensure_gpu_texture(sp->sprite_tex_file_key,
                                                                    sp->sprite_tex_path_id, -1);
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
                                unitas::Rect uv = unitas::sprite_rect_to_top_down_uv(
                                    sp->sprite_rect, te->width, te->height);
                                if (ws.sr->sr_flip_x || ws.sx < 0.0f) {
                                    uv.x += uv.width;
                                    uv.width = -uv.width;
                                }
                                if (ws.sr->sr_flip_y || ws.sy < 0.0f) {
                                    uv.y += uv.height;
                                    uv.height = -uv.height;
                                }
                                metal.draw_quad(unitas::QuadDrawCmd{
                                    te->handle, unitas::Rect{qx, qy, sw_px, sh_px}, uv,
                                    ws.sr->sr_color, ws.rot});
                            }
                        }
                    }

                    // Collect & sort active root Canvases by sortingOrder.
                    struct RootCanvas {
                        const unitas::NativeAssetObject* go = nullptr;
                        int32_t sorting_order = 0;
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
                        int32_t sort_order = 0;
                        bool has_cg = false;
                        bool touched_visible = false;
                        for (const auto* c : go->components) {
                            if (!c) continue;
                            if (c->class_id == 223 && c->enabled) {
                                has_canvas = true;
                                sort_order = c->canvas_sorting_order;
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
                                    anc_alpha = unitas::combine_canvas_group_alpha(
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
                            go, sort_order, is_loading, hold_loading ? 1.0f : anc_alpha,
                            anc_interact, anc_blocks});
                    }
                    std::stable_sort(root_canvases.begin(), root_canvases.end(),
                                     [](const RootCanvas& a, const RootCanvas& b) {
                                         return a.sorting_order < b.sorting_order;
                                     });

                    std::vector<unitas::UiQuadItem> ui_quads;
                    size_t ui_text_count = 0;
                    const unitas::Rect root_rect{0.0f, 0.0f, vw, vh};
                    float ui_scale = vh / 1080.0f;

                    auto compute_rect = [&](const unitas::NativeAssetObject* tr,
                                            const unitas::Rect& parent_rect) -> unitas::Rect {
                        unitas::UiRectInput ri{};
                        ri.anchor_min = tr->anchor_min;
                        ri.anchor_max = tr->anchor_max;
                        ri.anchored_position = {tr->anchored_position.x * ui_scale,
                                                tr->anchored_position.y * ui_scale};
                        ri.size_delta = {tr->size_delta.x * ui_scale, tr->size_delta.y * ui_scale};
                        ri.pivot = tr->pivot;
                        return unitas::solve_rect_transform(parent_rect, ri);
                    };

                    auto walk_ui = [&](auto&& fn, const unitas::NativeAssetObject* go,
                                       const unitas::Rect& parent_rect, float parent_alpha,
                                       bool parent_interactable, bool parent_blocks,
                                       const unitas::Rect* override_rect, float accum_rot,
                                       int depth) -> void {
                        if (!go || !go->active_self || depth > 24) return;
                        const unitas::NativeAssetObject* tr = go->transform;
                        if (!tr || tr->class_id != 224) return;

                        float eff_alpha = parent_alpha;
                        bool eff_interact = parent_interactable;
                        bool eff_blocks = parent_blocks;
                        for (const auto* comp : go->components) {
                            if (comp && comp->class_id == 225 && comp->enabled) {
                                eff_alpha = unitas::combine_canvas_group_alpha(
                                    eff_alpha, comp->canvas_alpha,
                                    comp->canvas_ignore_parent_groups);
                                eff_interact = comp->canvas_ignore_parent_groups
                                                   ? comp->canvas_interactable
                                                   : (eff_interact && comp->canvas_interactable);
                                eff_blocks = comp->canvas_ignore_parent_groups
                                                 ? comp->canvas_blocks_raycasts
                                                 : (eff_blocks && comp->canvas_blocks_raycasts);
                            }
                        }
                        if (eff_alpha <= 0.01f) return;

                        const unitas::Rect rect =
                            override_rect ? *override_rect : compute_rect(tr, parent_rect);
                        const float eff_rot =
                            accum_rot + quat_to_screen_rotation_rad(tr->local_rotation);

                        const unitas::LayoutGroupSpec* active_layout = nullptr;
                        int32_t fit_h = 0, fit_v = 0;
                        for (const auto* comp : go->components) {
                            if (!comp || !comp->enabled) continue;
                            if (comp->content_fit_h != 0) fit_h = comp->content_fit_h;
                            if (comp->content_fit_v != 0) fit_v = comp->content_fit_v;
                            if (comp->layout_group.kind != unitas::LayoutGroupKind::None) {
                                active_layout = &comp->layout_group;
                            }
                            if (comp->is_button && eff_interact && eff_blocks &&
                                rect.width > 1.0f && rect.height > 1.0f) {
                                hit_buttons.push_back(HitButton{comp, rect, go->name_utf8});
                            }
                            if (comp->ui_has_graphic && comp->ui_color.a > 0.01f) {
                                unitas::TextureHandle th = unitas::kNullTextureHandle;
                                unitas::Rect uv{0.0f, 0.0f, 1.0f, 1.0f};
                                if (!comp->ui_is_raw_image && comp->ui_sprite &&
                                    comp->ui_sprite->class_id == 213) {
                                    if (const auto* te = ensure_gpu_texture(
                                            comp->ui_sprite->sprite_tex_file_key,
                                            comp->ui_sprite->sprite_tex_path_id, -1)) {
                                        th = te->handle;
                                        uv = unitas::sprite_rect_to_top_down_uv(
                                            comp->ui_sprite->sprite_rect, te->width, te->height);
                                    }
                                } else if (comp->ui_is_raw_image && comp->ui_texture &&
                                           comp->ui_texture->class_id == 28) {
                                    if (const auto* te = ensure_gpu_texture(
                                            comp->ui_texture->file_key, comp->ui_texture->path_id,
                                            -1)) {
                                        th = te->handle;
                                        uv = comp->ui_uv_rect;
                                    }
                                }
                                if (th != unitas::kNullTextureHandle) {
                                    if (diag_ui && frame_idx == 25) {
                                        std::string chain;
                                        const auto* p = go;
                                        for (int d = 0; p && d < 8; ++d) {
                                            if (!chain.empty()) chain += " <- ";
                                            chain += p->name_utf8;
                                            p = (p->transform && p->transform->parent)
                                                    ? p->transform->parent->owner_go
                                                    : nullptr;
                                        }
                                        std::printf("[UI-DRAW] go=\"%s\" rect=(%.0f,%.0f,%.0f,%.0f) "
                                                    "alpha=%.2f rot=%.2f chain=\"%s\"\n",
                                                    go->name_utf8.c_str(), rect.x, rect.y,
                                                    rect.width, rect.height,
                                                    eff_alpha * comp->ui_color.a, eff_rot,
                                                    chain.c_str());
                                    }
                                    ui_quads.push_back(unitas::UiQuadItem{
                                        th, rect, uv, comp->ui_color, eff_alpha, eff_rot});
                                }
                            }
                            if (comp->ui_has_text && comp->ui_text_color.a > 0.01f &&
                                rect.width >= 8.0f && rect.height >= 8.0f) {
                                const std::string live = obj_bridge.read_live_ui_text(host, *comp);
                                if (!live.empty()) {
                                    const bool is_tmp =
                                        (comp->script_full_name.find("TMP") != std::string::npos ||
                                         comp->script_full_name.find("TMPro") != std::string::npos ||
                                         comp->script_full_name.find("TextMeshPro") !=
                                             std::string::npos);
                                    const float live_fs =
                                        obj_bridge.read_live_ui_font_size(host, *comp);
                                    const int32_t live_al =
                                        obj_bridge.read_live_ui_alignment(host, *comp);
                                    const float px = std::clamp(live_fs * ui_scale, 12.0f,
                                                                std::max(16.0f, rect.height * 0.72f));
                                    const CTTextAlignment align =
                                        map_text_alignment(live_al, is_tmp);
                                    if (const auto* te = get_or_create_text_tex(
                                            live, px, static_cast<uint32_t>(rect.width),
                                            static_cast<uint32_t>(rect.height), align)) {
                                        const float tw = std::min(rect.width,
                                                                  static_cast<float>(te->width));
                                        const float th = std::min(rect.height,
                                                                  static_cast<float>(te->height));
                                        float tx = rect.x + (rect.width - tw) * 0.5f;
                                        if (align == kCTTextAlignmentLeft) tx = rect.x;
                                        else if (align == kCTTextAlignmentRight) {
                                            tx = rect.x + rect.width - tw;
                                        }
                                        const float ty = rect.y + (rect.height - th) * 0.5f;
                                        if (diag_ui && frame_idx == 35) {
                                            std::printf("[TXT-DRAW] go=\"%s\" text=\"%s\" "
                                                        "px=%.1f rect=(%.0f,%.0f,%.0f,%.0f) "
                                                        "col=(%.2f,%.2f,%.2f,%.2f) a=%.2f\n",
                                                        go->name_utf8.c_str(), live.c_str(), px,
                                                        tx, ty, tw, th, comp->ui_text_color.r,
                                                        comp->ui_text_color.g,
                                                        comp->ui_text_color.b,
                                                        comp->ui_text_color.a, eff_alpha);
                                        }
                                        ui_quads.push_back(unitas::UiQuadItem{
                                            te->handle, unitas::Rect{tx, ty, tw, th},
                                            unitas::Rect{0.0f, 0.0f, 1.0f, 1.0f},
                                            comp->ui_text_color, eff_alpha, eff_rot});
                                        ++ui_text_count;
                                    }
                                }
                            }
                        }

                        if (active_layout) {
                            std::vector<const unitas::NativeAssetObject*> active_children;
                            std::vector<unitas::Vec2> child_sizes;
                            for (const auto* ch_tr : tr->children) {
                                if (!ch_tr || !ch_tr->owner_go || !ch_tr->owner_go->active_self ||
                                    ch_tr->class_id != 224) {
                                    continue;
                                }
                                active_children.push_back(ch_tr->owner_go);
                                const unitas::Rect nat_r = compute_rect(ch_tr, rect);
                                child_sizes.push_back(unitas::Vec2{
                                    std::max(1.0f, nat_r.width), std::max(1.0f, nat_r.height)});
                            }
                            unitas::LayoutGroupSpec scaled = *active_layout;
                            scaled.padding_left *= ui_scale;
                            scaled.padding_right *= ui_scale;
                            scaled.padding_top *= ui_scale;
                            scaled.padding_bottom *= ui_scale;
                            scaled.spacing *= ui_scale;
                            scaled.grid_spacing = {scaled.grid_spacing.x * ui_scale,
                                                   scaled.grid_spacing.y * ui_scale};
                            scaled.cell_size = {scaled.cell_size.x * ui_scale,
                                                scaled.cell_size.y * ui_scale};
                            // Apply ContentSizeFitter preferred size using RectTransform.pivot
                            // (e.g. VerticalLayoutGroup with sizeDelta.y=0 and pivot.y=0 grows UP).
                            unitas::Rect layout_rect = rect;
                            if (scaled.kind == unitas::LayoutGroupKind::Vertical &&
                                !child_sizes.empty()) {
                                float pref_h = scaled.padding_top + scaled.padding_bottom +
                                               scaled.spacing *
                                                   static_cast<float>(child_sizes.size() - 1u);
                                for (const auto& cs : child_sizes) pref_h += cs.y;
                                if ((fit_v != 0 || layout_rect.height < 1.0f) &&
                                    pref_h > layout_rect.height) {
                                    const float dh = pref_h - layout_rect.height;
                                    layout_rect.y -= dh * (1.0f - tr->pivot.y);
                                    layout_rect.height = pref_h;
                                }
                            } else if (scaled.kind == unitas::LayoutGroupKind::Horizontal &&
                                       !child_sizes.empty()) {
                                float pref_w = scaled.padding_left + scaled.padding_right +
                                               scaled.spacing *
                                                   static_cast<float>(child_sizes.size() - 1u);
                                for (const auto& cs : child_sizes) pref_w += cs.x;
                                if ((fit_h != 0 || layout_rect.width < 1.0f) &&
                                    pref_w > layout_rect.width) {
                                    const float dw = pref_w - layout_rect.width;
                                    layout_rect.x -= dw * tr->pivot.x;
                                    layout_rect.width = pref_w;
                                }
                            }
                            const auto solved =
                                unitas::solve_layout_group_children(layout_rect, scaled,
                                                                    child_sizes);
                            for (size_t ci = 0; ci < active_children.size(); ++ci) {
                                fn(fn, active_children[ci], rect, eff_alpha, eff_interact,
                                   eff_blocks, &solved[ci], eff_rot, depth + 1);
                            }
                        } else {
                            for (const auto* ch_tr : tr->children) {
                                if (ch_tr && ch_tr->owner_go) {
                                    fn(fn, ch_tr->owner_go, rect, eff_alpha, eff_interact,
                                       eff_blocks, nullptr, eff_rot, depth + 1);
                                }
                            }
                        }
                    };

                    for (const auto& rc : root_canvases) {
                        // Compute per-Canvas scale factor from CanvasScaler (ScaleWithScreenSize).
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
                        // Root ScreenSpace Canvas always fills the viewport rect (matching Unity).
                        walk_ui(walk_ui, rc.go, root_rect, rc.anc_alpha, rc.anc_interact,
                                rc.anc_blocks, &root_rect, 0.0f, 0);
                    }
                    if (!ui_quads.empty()) {
                        unitas::submit_ui_quads(metal, ui_quads);
                    }
                    if (ui_quads.size() != last_ui_quads || ui_text_count != last_ui_texts ||
                        hit_buttons.size() != last_buttons) {
                        last_ui_quads = ui_quads.size();
                        last_ui_texts = ui_text_count;
                        last_buttons = hit_buttons.size();
                        std::printf("[UI] quads=%zu texts=%zu buttons=%zu canvases=%zu frame=%d\n",
                                    last_ui_quads, last_ui_texts, last_buttons,
                                    root_canvases.size(), frame_idx);
                    }
                    if (diag_ui && frame_idx == 20) {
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
                            std::printf("[UI-DIAG] canvas=\"%s\" active=%d prefab=%d has_cg=%d "
                                        "alpha=%.2f touched=%d children=%zu\n",
                                        go->name_utf8.c_str(), go->active_self ? 1 : 0,
                                        go->is_prefab_template ? 1 : 0, has_cg ? 1 : 0, alpha,
                                        touched ? 1 : 0,
                                        go->transform ? go->transform->children.size() : 0u);
                        }
                        size_t n_lg = 0, n_btn = 0, n_txt = 0;
                        std::string sample_txt;
                        for (const auto& up : obj_bridge.objects()) {
                            const auto* c = up.get();
                            if (!c || c->class_id != 114) continue;
                            if (c->layout_group.kind != unitas::LayoutGroupKind::None) ++n_lg;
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
                    if (!diag_go_name.empty() && frame_idx == 25) {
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
                            auto dump_go = [&](auto&& fn, const unitas::NativeAssetObject* go,
                                               const unitas::Rect& pr, int depth) -> void {
                                if (!go || depth > 8 || !go->transform) return;
                                const auto* tr = go->transform;
                                const unitas::Rect rc =
                                    (depth == 0) ? root_rect : compute_rect(tr, pr);
                                std::string indent(static_cast<size_t>(depth * 2), ' ');
                                std::string info;
                                for (const auto* c : go->components) {
                                    if (!c) continue;
                                    if (c->class_id == 223) info += " [Canvas]";
                                    if (c->class_id == 225) {
                                        info += " [CG a=" + std::to_string(c->canvas_alpha) +
                                                " t=" + (c->canvas_alpha_touched ? "1" : "0") +
                                                " e=" + (c->enabled ? "1" : "0") + "]";
                                    }
                                    if (c->ui_has_graphic) {
                                        info += " [Img sp=" +
                                                std::to_string(c->ui_sprite ? 1 : 0) +
                                                " a=" + std::to_string(c->ui_color.a) + "]";
                                    }
                                    if (c->class_id == 114 && c->canvas_scale_mode != 0) {
                                        info += " [Scaler m=" +
                                                std::to_string(c->canvas_scale_mode) + " ref=" +
                                                std::to_string(
                                                    static_cast<int>(c->canvas_ref_resolution.x)) +
                                                "x" +
                                                std::to_string(
                                                    static_cast<int>(c->canvas_ref_resolution.y)) +
                                                " mw=" + std::to_string(c->canvas_match_wh) + "]";
                                    }
                                    if (c->layout_group.kind != unitas::LayoutGroupKind::None) {
                                        info += " [LG kind=" +
                                                std::to_string(
                                                    static_cast<int>(c->layout_group.kind)) +
                                                " sp=" +
                                                std::to_string(c->layout_group.spacing) +
                                                " al=" +
                                                std::to_string(c->layout_group.child_alignment) +
                                                " cw=" +
                                                (c->layout_group.control_width ? "1" : "0") +
                                                " ch=" +
                                                (c->layout_group.control_height ? "1" : "0") +
                                                " ew=" +
                                                (c->layout_group.force_expand_width ? "1" : "0") +
                                                " eh=" +
                                                (c->layout_group.force_expand_height ? "1" : "0") +
                                                "]";
                                    }
                                    if (c->is_button) info += " [Btn]";
                                    if (c->ui_has_text) {
                                        info += " [Txt=\"" + c->ui_text + "\"]";
                                    }
                                }
                                std::printf("[GO-DUMP] %s\"%s\" act=%d r=(%.0f,%.0f,%.0f,%.0f)"
                                            " anc=(%.2f,%.2f)-(%.2f,%.2f) sd=(%.0f,%.0f)%s\n",
                                            indent.c_str(), go->name_utf8.c_str(),
                                            go->active_self ? 1 : 0, rc.x, rc.y, rc.width,
                                            rc.height, tr->anchor_min.x, tr->anchor_min.y,
                                            tr->anchor_max.x, tr->anchor_max.y, tr->size_delta.x,
                                            tr->size_delta.y, info.c_str());
                                for (const auto* ch : tr->children) {
                                    if (ch && ch->owner_go) fn(fn, ch->owner_go, rc, depth + 1);
                                }
                            };
                            dump_go(dump_go, target, root_rect, 0);
                        }
                    }
                }

                // Subtle translucent bottom status strip.
                const float bar_h = std::max(20.0f, vh * 0.04f);
                metal.draw_quad(unitas::QuadDrawCmd{
                    unitas::kNullTextureHandle,
                    unitas::Rect{0.0f, vh - bar_h, vw, bar_h},
                    unitas::Rect{0.0f, 0.0f, 1.0f, 1.0f},
                    unitas::Color{0.03f, 0.04f, 0.08f, 0.45f},
                });
                metal.end_frame();
                obj_bridge.end_input_frame();
                ++frame_idx;
            }
        }

        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();
        unitas_script_stats_t stats{};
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

        for (auto& [k, e] : text_textures) {
            metal.destroy_texture(e.handle);
        }
        for (auto& [k, e] : gpu_textures) {
            metal.destroy_texture(e.handle);
        }
        metal.shutdown();
        [window close];
#if defined(UNITAS_HAS_AVAUDIO)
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
