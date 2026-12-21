#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <QuartzCore/CAMetalLayer.h>

#include "leanclr_backend.h"
#include "unitas/assets/asset_database.hpp"
#include "unitas/assets/binary_reader.hpp"
#include "unitas/assets/fsb5.hpp"
#include "unitas/assets/fsb5_vorbis_ogg.hpp"
#include "unitas/assets/object_decoders.hpp"
#include "unitas/assets/player_probe.hpp"
#include "unitas/engine/runtime.hpp"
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
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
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

int parse_int_flag(std::string_view arg, std::string_view prefix, int fallback) {
    if (!arg.starts_with(prefix)) return fallback;
    const std::string val(arg.substr(prefix.size()));
    return std::max(0, std::atoi(val.c_str()));
}

std::string parse_str_flag(std::string_view arg, std::string_view prefix) {
    if (!arg.starts_with(prefix)) return {};
    return std::string(arg.substr(prefix.size()));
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
                         "[--frames=N] [--silent] [--vorbis-headers=<dir>] "
                         "[--width=1280] [--height=720]\n");
            return 2;
        }
        const std::string game_dir = argv[1];
        const std::string bcl_dir = argv[2];
        int max_frames = 0; // 0 = run until window closes
        int trigger_new_game_frame = -1;
        bool enable_auto_play = false;
        bool enable_skip = false;
        bool silent = false;
        std::string vorbis_dir;
        uint32_t win_w = 1280u;
        uint32_t win_h = 720u;

        for (int i = 3; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg.starts_with("--frames=")) {
                max_frames = parse_int_flag(arg, "--frames=", 0);
            } else if (arg.starts_with("--trigger-new-game-frame=")) {
                trigger_new_game_frame = parse_int_flag(arg, "--trigger-new-game-frame=", -1);
            } else if (arg == "--auto-play") {
                enable_auto_play = true;
            } else if (arg == "--skip") {
                enable_skip = true;
            } else if (arg == "--silent") {
                silent = true;
            } else if (arg.starts_with("--vorbis-headers=")) {
                vorbis_dir = parse_str_flag(arg, "--vorbis-headers=");
            } else if (arg.starts_with("--width=")) {
                win_w = static_cast<uint32_t>(std::max(320, parse_int_flag(arg, "--width=", 1280)));
            } else if (arg.starts_with("--height=")) {
                win_h = static_cast<uint32_t>(std::max(240, parse_int_flag(arg, "--height=", 720)));
            }
        }

        auto probe_r = unitas::probe_player_directory(game_dir);
        if (!probe_r) {
            std::fprintf(stderr, "error: probe failed: %s\n", probe_r.error().message.c_str());
            return 1;
        }
        const std::string data_dir = probe_r.value().data_dir_path;
        const std::string managed_dir = (fs::path(data_dir) / "Managed").string();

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
        if (auto r = runtime.initialize(cfg); !r) {
            std::fprintf(stderr, "error: runtime init failed: %s\n", r.error().message.c_str());
            host->vtable->destroy(host);
            return 1;
        }

        // 2. Initialize AssetDatabase and core managed assemblies.
        unitas::AssetDatabase assets(data_dir);
        if (auto gi = assets.load_global_indices(); gi) {
            std::printf("[ASSETS] ResourceManager entries=%zu unity=%s\n",
                        assets.resource_entry_count(),
                        probe_r.value().unity_version.raw.c_str());
        } else {
            std::printf("[ASSETS] load_global_indices skipped: %s\n", gi.error().message.c_str());
        }

        unitas_vm_assembly_t asm_core = UNITAS_VM_HANDLE_NULL;
        if (host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr, 0, &asm_core,
                                              &err) == UNITAS_SCRIPT_OK) {
            runtime.register_loaded_assembly("UnityEngine.CoreModule", asm_core);
        }

        unitas::UnityObjectBridge obj_bridge;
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
        const std::string title_str = "Unitas Player — " + fs::path(game_dir).filename().string();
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

        // 6. Preload core game assemblies.
        const std::vector<std::string> targets{
            "mscorlib",
            "Newtonsoft.Json",
            "Assembly-CSharp",
            "Elringus.Naninovel.Runtime",
            "Live2D.Cubism",
            "DOTween",
        };
        for (const auto& name : targets) {
            unitas_vm_assembly_t asm_h = UNITAS_VM_HANDLE_NULL;
            err_buf[0] = '\0';
            if (host->vtable->load_assembly_bytes(host, name.c_str(), nullptr, 0, &asm_h, &err) ==
                UNITAS_SCRIPT_OK) {
                runtime.register_loaded_assembly(name, asm_h);
            }
        }

        auto load_asm = [&](const char* name) -> unitas_vm_assembly_t {
            unitas_vm_assembly_t h = UNITAS_VM_HANDLE_NULL;
            (void)host->vtable->load_assembly_bytes(host, name, nullptr, 0, &h, &err);
            return h;
        };
        const unitas_vm_assembly_t asm_mscorlib = load_asm("mscorlib");
        const unitas_vm_assembly_t asm_nani = load_asm("Elringus.Naninovel.Runtime");

        // 7. Wire UnitySynchronizationContext + Awaitable + System.Threading.Thread.Sleep.
        unitas_vm_class_t cls_sync = 0, cls_aw = 0, cls_thread = 0, cls_eng = 0;
        unitas_vm_method_t m_sync_init = 0, m_sync_exec = 0;
        unitas_vm_method_t m_aw_upd = 0, m_aw_eof = 0;
        unitas_vm_method_t m_sleep = 0;
        unitas_vm_method_t m_eng_inited = 0;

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
        if (asm_nani != UNITAS_VM_HANDLE_NULL &&
            host->vtable->find_class(host, asm_nani, "Naninovel", "Engine", &cls_eng) ==
                UNITAS_SCRIPT_OK) {
            (void)host->vtable->find_method(host, cls_eng, "get_Initialized", 0u, &m_eng_inited);
        }

        // 8. Boot Naninovel RuntimeInitializer.
        if (asm_nani != UNITAS_VM_HANDLE_NULL) {
            unitas_vm_class_t cls_ri = 0;
            if (host->vtable->find_class(host, asm_nani, "Naninovel", "RuntimeInitializer",
                                         &cls_ri) == UNITAS_SCRIPT_OK) {
                unitas_vm_method_t m_sub = 0, m_loaded = 0;
                if (host->vtable->find_method(host, cls_ri, "OnSubsystemRegistration", 0u,
                                              &m_sub) == UNITAS_SCRIPT_OK) {
                    err_buf[0] = '\0';
                    (void)host->vtable->invoke_method(host, m_sub, UNITAS_VM_HANDLE_NULL, 0u,
                                                      nullptr, nullptr, &err);
                }
                (void)runtime.step_frame(1.0f / 60.0f);
                if (host->vtable->find_method(host, cls_ri, "OnApplicationLoaded", 0u, &m_loaded) ==
                    UNITAS_SCRIPT_OK) {
                    err_buf[0] = '\0';
                    const auto lr = host->vtable->invoke_method(
                        host, m_loaded, UNITAS_VM_HANDLE_NULL, 0u, nullptr, nullptr, &err);
                    std::printf("[BOOT] OnApplicationLoaded status=%d %s\n", static_cast<int>(lr),
                                err_buf);
                }
            }
        }

        // 9. Main 60 FPS interactive loop.
        const auto t0 = std::chrono::steady_clock::now();
        auto last_frame_t = t0;
        auto invoke_player_toggle = [&](const char* method_name) {
            unitas_vm_class_t cls_type = 0, cls_sp = 0;
            unitas_vm_method_t m_get_type = 0, m_get_svc = 0, m_toggle = 0;
            if (host->vtable->find_class(host, asm_mscorlib, "System", "Type", &cls_type) !=
                    UNITAS_SCRIPT_OK ||
                host->vtable->find_method(host, cls_type, "GetType", 1u, &m_get_type) !=
                    UNITAS_SCRIPT_OK ||
                cls_eng == 0 ||
                host->vtable->find_method(host, cls_eng, "GetService", 1u, &m_get_svc) !=
                    UNITAS_SCRIPT_OK ||
                asm_nani == 0 ||
                host->vtable->find_class(host, asm_nani, "Naninovel", "ScriptPlayer", &cls_sp) !=
                    UNITAS_SCRIPT_OK ||
                host->vtable->find_method(host, cls_sp, method_name, 0u, &m_toggle) !=
                    UNITAS_SCRIPT_OK) {
                std::printf("[INPUT] %s lookup failed\n", method_name);
                return;
            }
            const char* tname = "Naninovel.IScriptPlayer, Elringus.Naninovel.Runtime";
            unitas_value_t targ{};
            targ.kind = UNITAS_VAL_UTF8_VIEW;
            targ.as.utf8 = {tname, std::strlen(tname)};
            unitas_value_t tres{};
            err_buf[0] = '\0';
            if (host->vtable->invoke_method(host, m_get_type, UNITAS_VM_HANDLE_NULL, 1u, &targ,
                                            &tres, &err) != UNITAS_SCRIPT_OK ||
                tres.as.obj == UNITAS_VM_HANDLE_NULL) {
                std::printf("[INPUT] Type.GetType failed: %s\n", err_buf);
                return;
            }
            unitas_value_t sres{};
            err_buf[0] = '\0';
            if (host->vtable->invoke_method(host, m_get_svc, UNITAS_VM_HANDLE_NULL, 1u, &tres,
                                            &sres, &err) != UNITAS_SCRIPT_OK ||
                sres.as.obj == UNITAS_VM_HANDLE_NULL) {
                std::printf("[INPUT] Engine.GetService(IScriptPlayer) failed: %s\n", err_buf);
                return;
            }
            err_buf[0] = '\0';
            const auto tr = host->vtable->invoke_method(host, m_toggle, sres.as.obj, 0u, nullptr,
                                                        nullptr, &err);
            std::printf("[INPUT] ScriptPlayer.%s ok=%d %s\n", method_name,
                        tr == UNITAS_SCRIPT_OK ? 1 : 0, err_buf);
        };

        int frame_idx = 0;
        int32_t nani_inited = 0;
        bool quit_requested = false;
        bool trigger_new_game_now = false;
        bool toggle_auto_now = false;
        bool toggle_skip_now = false;
        bool applied_mode_flags = false;

        while (!quit_requested && window.visible &&
               (max_frames == 0 || frame_idx < max_frames)) {
            @autoreleasepool {
                NSEvent* ev = nil;
                while ((ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                                untilDate:nil
                                                   inMode:NSDefaultRunLoopMode
                                                  dequeue:YES]) != nil) {
                    if (ev.type == NSEventTypeKeyDown && !ev.isARepeat) {
                        if (ev.keyCode == 53 /* Escape */) {
                            quit_requested = true;
                        } else if (ev.keyCode == 36 /* Return */ || ev.keyCode == 45 /* N */) {
                            trigger_new_game_now = true;
                        } else if (ev.keyCode == 0 /* A */) {
                            toggle_auto_now = true;
                        } else if (ev.keyCode == 1 /* S */) {
                            toggle_skip_now = true;
                        }
                    }
                    [NSApp sendEvent:ev];
                }
                if (quit_requested) break;
                if (nani_inited != 0 && !applied_mode_flags &&
                    (trigger_new_game_frame < 0 || frame_idx > trigger_new_game_frame + 5)) {
                    applied_mode_flags = true;
                    if (enable_auto_play) toggle_auto_now = true;
                    if (enable_skip) toggle_skip_now = true;
                }
                if (nani_inited != 0 && toggle_auto_now) {
                    toggle_auto_now = false;
                    invoke_player_toggle("ToggleAutoPlay");
                }
                if (nani_inited != 0 && toggle_skip_now) {
                    toggle_skip_now = false;
                    invoke_player_toggle("ToggleSkip");
                }
                if (nani_inited != 0 &&
                    (trigger_new_game_now ||
                     (trigger_new_game_frame >= 0 && frame_idx == trigger_new_game_frame))) {
                    trigger_new_game_now = false;
                    err_buf[0] = '\0';
                    const bool ctp_aw = obj_bridge.invoke_behaviour_method(
                        host, "Naninovel.UI.ClickThroughPanel", "Awake", &err);
                    std::printf("[INPUT] ClickThroughPanel.Awake ok=%d %s\n", ctp_aw ? 1 : 0,
                                err_buf);
                    err_buf[0] = '\0';
                    const bool tm_aw = obj_bridge.invoke_behaviour_method(
                        host, "Naninovel.UI.TitleMenu", "Awake", &err);
                    std::printf("[INPUT] TitleMenu.Awake ok=%d %s\n", tm_aw ? 1 : 0, err_buf);
                    err_buf[0] = '\0';
                    const bool tm_sh = obj_bridge.invoke_behaviour_method(
                        host, "Naninovel.UI.TitleMenu", "Show", &err);
                    std::printf("[INPUT] TitleMenu.Show ok=%d %s\n", tm_sh ? 1 : 0, err_buf);
                    err_buf[0] = '\0';
                    const bool aw_ok = obj_bridge.invoke_behaviour_method(
                        host, "Naninovel.UI.TitleNewGameButton", "Awake", &err);
                    std::printf("[INPUT] TitleNewGameButton.Awake ok=%d %s\n", aw_ok ? 1 : 0,
                                err_buf);
                    err_buf[0] = '\0';
                    const bool st_ok = obj_bridge.invoke_behaviour_method(
                        host, "Naninovel.UI.TitleNewGameButton", "Start", &err);
                    std::printf("[INPUT] TitleNewGameButton.Start ok=%d %s\n", st_ok ? 1 : 0,
                                err_buf);
                    err_buf[0] = '\0';
                    const bool ok = obj_bridge.invoke_behaviour_method(
                        host, "Naninovel.UI.TitleNewGameButton", "OnButtonClick", &err);
                    std::printf("[INPUT] TitleNewGameButton.OnButtonClick frame=%d ok=%d %s\n",
                                frame_idx, ok ? 1 : 0, err_buf);
                }

                const auto now = std::chrono::steady_clock::now();
                const float dt = std::clamp(
                    std::chrono::duration<float>(now - last_frame_t).count(), 1.0f / 240.0f, 0.1f);
                last_frame_t = now;

                // Release LeanCLR cooperative execution lock briefly so ThreadPool async IO runs.
                if (m_sleep != 0 && (nani_inited == 0 || frame_idx < 30)) {
                    unitas_value_t ms_arg{};
                    ms_arg.kind = UNITAS_VAL_I32;
                    ms_arg.as.i32 = (nani_inited == 0) ? 5 : 2;
                    (void)host->vtable->invoke_method(host, m_sleep, UNITAS_VM_HANDLE_NULL, 1u,
                                                      &ms_arg, nullptr, &err);
                }

                (void)runtime.step_frame(dt);
                obj_bridge.pump_async_operations(host);
                obj_bridge.tick_behaviour_update(host);
                if (m_aw_upd != 0) {
                    err_buf[0] = '\0';
                    const auto ur = host->vtable->invoke_method(host, m_aw_upd, UNITAS_VM_HANDLE_NULL,
                                                                0u, nullptr, nullptr, &err);
                    if (ur != UNITAS_SCRIPT_OK) {
                        std::printf("[AW_UPD] status=%d %s\n", static_cast<int>(ur), err_buf);
                    }
                }
                if (m_aw_eof != 0) {
                    err_buf[0] = '\0';
                    const auto er = host->vtable->invoke_method(host, m_aw_eof, UNITAS_VM_HANDLE_NULL,
                                                                0u, nullptr, nullptr, &err);
                    if (er != UNITAS_SCRIPT_OK) {
                        std::printf("[AW_EOF] status=%d %s\n", static_cast<int>(er), err_buf);
                    }
                }
                if (m_sync_exec != 0) {
                    err_buf[0] = '\0';
                    const auto sr = host->vtable->invoke_method(
                        host, m_sync_exec, UNITAS_VM_HANDLE_NULL, 0u, nullptr, nullptr, &err);
                    if (sr != UNITAS_SCRIPT_OK) {
                        std::printf("[SYNC] status=%d %s\n", static_cast<int>(sr), err_buf);
                    }
                }

                if (nani_inited == 0 && m_eng_inited != 0) {
                    unitas_value_t fv{};
                    if (host->vtable->invoke_method(host, m_eng_inited, UNITAS_VM_HANDLE_NULL, 0u,
                                                    nullptr, &fv, &err) == UNITAS_SCRIPT_OK &&
                        fv.as.b != 0) {
                        nani_inited = 1;
                        std::printf("[BOOT] Naninovel.Engine.Initialized=1 at frame=%d\n",
                                    frame_idx);
                    }
                }

                // Process newly bound Texture2D assets on the main thread and upload to Metal.
                for (const auto& req : tex_queue) {
                    const std::string key = req.file_key + "#" + std::to_string(req.path_id);
                    if (auto it = gpu_textures.find(key); it != gpu_textures.end()) {
                        it->second.last_frame = frame_idx;
                        if (it->second.width >= 256u && it->second.height >= 256u) {
                            active_bg_key = key;
                        }
                        continue;
                    }
                    if (failed_textures.contains(key)) continue;
                    auto sf_r = assets.load_file(req.file_key);
                    if (!sf_r) {
                        failed_textures.insert(key);
                        continue;
                    }
                    auto ref_r = assets.find_object(*sf_r.value(), req.path_id);
                    if (!ref_r) {
                        failed_textures.insert(key);
                        continue;
                    }
                    auto meta_r = unitas::decode_texture2d_meta(
                        ref_r.value().payload, sf_r.value()->file.unity_version,
                        sf_r.value()->file.header.big_endian);
                    if (!meta_r || meta_r.value().width < 16 || meta_r.value().height < 16 ||
                        meta_r.value().width > 4096 || meta_r.value().height > 4096) {
                        failed_textures.insert(key);
                        continue;
                    }
                    auto dec_r = assets.decode_texture_rgba8(*sf_r.value(), meta_r.value(),
                                                             ref_r.value().payload);
                    if (!dec_r) {
                        failed_textures.insert(key);
                        continue;
                    }
                    auto th_r = metal.create_texture_rgba8(dec_r.value().width,
                                                           dec_r.value().height,
                                                           dec_r.value().pixels);
                    if (!th_r) {
                        failed_textures.insert(key);
                        continue;
                    }
                    ++tex_uploaded;
                    gpu_textures.emplace(key, GpuTextureEntry{
                                                  th_r.value(),
                                                  dec_r.value().width,
                                                  dec_r.value().height,
                                                  meta_r.value().name,
                                                  frame_idx,
                                              });
                    if (dec_r.value().width >= 256u && dec_r.value().height >= 256u) {
                        active_bg_key = key;
                    }
                    std::printf("[TEX] uploaded \"%s\" (%s) %ux%u fmt=%s name_id=%d frame=%d\n",
                                meta_r.value().name.c_str(), key.c_str(), dec_r.value().width,
                                dec_r.value().height,
                                unitas::texture_format_name(meta_r.value().texture_format),
                                req.name_id, frame_idx);
                }
                tex_queue.clear();

#if defined(UNITAS_HAS_AVAUDIO)
                if (audio_ready) audio.update(dt);
#endif

                const NSSize bsz = view.bounds.size;
                const uint32_t cur_w =
                    static_cast<uint32_t>(std::max<CGFloat>(1.0, bsz.width * scale));
                const uint32_t cur_h =
                    static_cast<uint32_t>(std::max<CGFloat>(1.0, bsz.height * scale));
                metal.resize(cur_w, cur_h);

                metal.begin_frame(
                    unitas::FrameClearParams{{0.05f, 0.06f, 0.10f, 1.0f}, true, true});
                if (!active_bg_key.empty()) {
                    const auto& tex = gpu_textures.at(active_bg_key);
                    const float vw = static_cast<float>(cur_w);
                    const float vh = static_cast<float>(cur_h);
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
                // Subtle translucent bottom status strip.
                const float vw = static_cast<float>(cur_w);
                const float vh = static_cast<float>(cur_h);
                const float bar_h = std::max(20.0f, vh * 0.045f);
                metal.draw_quad(unitas::QuadDrawCmd{
                    unitas::kNullTextureHandle,
                    unitas::Rect{0.0f, vh - bar_h, vw, bar_h},
                    unitas::Rect{0.0f, 0.0f, 1.0f, 1.0f},
                    unitas::Color{0.03f, 0.04f, 0.08f, 0.55f},
                });
                metal.end_frame();
                ++frame_idx;
            }
        }

        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();
        unitas_script_stats_t stats{};
        (void)host->vtable->get_stats(host, &stats);
        std::printf("player_summary initialized=%d frames=%d drawables=%llu "
                    "tex_bound=%llu tex_uploaded=%llu active_bg=\"%s\" "
                    "audio_plays=%llu audio_voices=%llu assemblies=%llu "
                    "method_invokes=%llu icall_invokes=%llu elapsed_ms=%lld\n",
                    nani_inited, frame_idx,
                    static_cast<unsigned long long>(metal.presented_drawables()),
                    static_cast<unsigned long long>(tex_bound_events),
                    static_cast<unsigned long long>(tex_uploaded),
                    active_bg_key.empty() ? "" : gpu_textures.at(active_bg_key).name.c_str(),
                    static_cast<unsigned long long>(audio_play_events),
                    static_cast<unsigned long long>(audio_voices_started),
                    static_cast<unsigned long long>(stats.loaded_assemblies),
                    static_cast<unsigned long long>(stats.method_invokes),
                    static_cast<unsigned long long>(stats.icall_invokes),
                    static_cast<long long>(elapsed_ms));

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
        return (nani_inited != 0 && metal.presented_drawables() > 0) ? 0 : 1;
    }
}
