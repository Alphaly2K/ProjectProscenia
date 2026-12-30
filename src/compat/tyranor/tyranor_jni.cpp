#include "proscenia/compat/tyranor_adapter.hpp"

#include "proscenia/assets/asset_database.hpp"
#include "proscenia/assets/binary_reader.hpp"
#include "proscenia/assets/boot_manifests.hpp"
#include "proscenia/assets/fsb5.hpp"
#include "proscenia/assets/fsb5_vorbis_ogg.hpp"
#include "proscenia/assets/object_decoders.hpp"
#if defined(PROSCENIA_HAS_STB_VORBIS)
#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"
#endif
#include "proscenia/core/log.hpp"
#include "proscenia/engine/image_codec.hpp"
#include "proscenia/engine/player_frame_renderer.hpp"
#include "proscenia/engine/runtime.hpp"
#include "proscenia/engine/ui_layout.hpp"
#include "proscenia/engine/ui_scene_utils.hpp"
#include "proscenia/engine/unity_object_bridge.hpp"

#if defined(PROSCENIA_HAS_GLES)
#include "proscenia/render/gles_render_backend.hpp"
#endif

#if defined(PROSCENIA_HAS_AAUDIO)
#include "proscenia/audio/aaudio_backend.hpp"
#endif

#if defined(PROSCENIA_HAS_LEANCLR)
#include "leanclr_backend.h"
#endif

#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <signal.h>
#include <sstream>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <unwind.h>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr const char* kLogTag = "ProsceniaTyranor";

using proscenia::compute_slider_norm;
using proscenia::normalize_font_key;
using proscenia::resolve_ui_click_target;
using proscenia::UiHitEntry;

JavaVM* g_jvm = nullptr;
jclass g_activity_cls = nullptr;
jmethodID g_register_font_mid = nullptr;
jmethodID g_raster_text_mid = nullptr;
jmethodID g_raster_text_styled_mid = nullptr;

bool register_embedded_font_android(const std::string& key, const std::vector<uint8_t>& bytes,
                                    const std::string& cache_dir) {
    if (key.empty() || bytes.empty() || cache_dir.empty() || !g_jvm || !g_activity_cls ||
        !g_register_font_mid) {
        return false;
    }
    JNIEnv* env = nullptr;
    bool attached = false;
    const jint get_rc = g_jvm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (get_rc == JNI_EDETACHED) {
        if (g_jvm->AttachCurrentThread(&env, nullptr) != JNI_OK || !env) return false;
        attached = true;
    } else if (get_rc != JNI_OK || !env) {
        return false;
    }
    bool ok = false;
    jstring jkey = env->NewStringUTF(key.c_str());
    jstring jdir = env->NewStringUTF(cache_dir.c_str());
    jbyteArray jbytes = env->NewByteArray(static_cast<jsize>(bytes.size()));
    if (jkey && jdir && jbytes) {
        env->SetByteArrayRegion(jbytes, 0, static_cast<jsize>(bytes.size()),
                                reinterpret_cast<const jbyte*>(bytes.data()));
        ok = (env->CallStaticBooleanMethod(g_activity_cls, g_register_font_mid, jkey, jbytes,
                                           jdir) == JNI_TRUE);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            ok = false;
        }
    }
    if (jbytes) env->DeleteLocalRef(jbytes);
    if (jdir) env->DeleteLocalRef(jdir);
    if (jkey) env->DeleteLocalRef(jkey);
    if (attached) g_jvm->DetachCurrentThread();
    return ok;
}

bool rasterize_text_android(const std::string& text, float px_size, uint32_t max_w, uint32_t max_h,
                            int32_t horiz_align, const std::string& font_key, uint32_t& out_w,
                            uint32_t& out_h, std::vector<uint8_t>& out_rgba,
                            const std::vector<uint8_t>* char_alpha = nullptr,
                            const std::vector<uint8_t>* char_rgba = nullptr) {
    const bool want_styled =
        (char_alpha && !char_alpha->empty()) || (char_rgba && !char_rgba->empty());
    if (text.empty() || max_w == 0u || max_h == 0u || !g_jvm || !g_activity_cls ||
        (!g_raster_text_mid && !g_raster_text_styled_mid)) {
        return false;
    }
    JNIEnv* env = nullptr;
    bool attached = false;
    const jint get_rc = g_jvm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (get_rc == JNI_EDETACHED) {
        if (g_jvm->AttachCurrentThread(&env, nullptr) != JNI_OK || !env) return false;
        attached = true;
    } else if (get_rc != JNI_OK || !env) {
        return false;
    }
    bool ok = false;
    jstring jtext = env->NewStringUTF(text.c_str());
    jstring jfont = font_key.empty() ? nullptr : env->NewStringUTF(font_key.c_str());
    jintArray jdims = env->NewIntArray(2);
    jbyteArray jalpha = nullptr;
    jbyteArray jrgba_in = nullptr;
    if (jtext && jdims) {
        jbyteArray jrgba = nullptr;
        if (want_styled && g_raster_text_styled_mid) {
            if (char_alpha && !char_alpha->empty()) {
                jalpha = env->NewByteArray(static_cast<jsize>(char_alpha->size()));
                if (jalpha) {
                    env->SetByteArrayRegion(jalpha, 0, static_cast<jsize>(char_alpha->size()),
                                            reinterpret_cast<const jbyte*>(char_alpha->data()));
                }
            }
            if (char_rgba && !char_rgba->empty()) {
                jrgba_in = env->NewByteArray(static_cast<jsize>(char_rgba->size()));
                if (jrgba_in) {
                    env->SetByteArrayRegion(jrgba_in, 0, static_cast<jsize>(char_rgba->size()),
                                            reinterpret_cast<const jbyte*>(char_rgba->data()));
                }
            }
            jrgba = static_cast<jbyteArray>(env->CallStaticObjectMethod(
                g_activity_cls, g_raster_text_styled_mid, jtext, static_cast<jfloat>(px_size),
                static_cast<jint>(max_w), static_cast<jint>(max_h),
                static_cast<jint>(horiz_align), jfont, jalpha, jrgba_in, jdims));
        } else if (g_raster_text_mid) {
            jrgba = static_cast<jbyteArray>(env->CallStaticObjectMethod(
                g_activity_cls, g_raster_text_mid, jtext, static_cast<jfloat>(px_size),
                static_cast<jint>(max_w), static_cast<jint>(max_h),
                static_cast<jint>(horiz_align), jfont, jdims));
        }
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        } else if (jrgba) {
            jint dims[2] = {0, 0};
            env->GetIntArrayRegion(jdims, 0, 2, dims);
            const jsize got = env->GetArrayLength(jrgba);
            if (dims[0] > 0 && dims[1] > 0) {
                const size_t need = static_cast<size_t>(dims[0]) * static_cast<size_t>(dims[1]) * 4u;
                if (static_cast<size_t>(got) >= need) {
                    out_rgba.resize(need);
                    env->GetByteArrayRegion(jrgba, 0, static_cast<jsize>(need),
                                            reinterpret_cast<jbyte*>(out_rgba.data()));
                    out_w = static_cast<uint32_t>(dims[0]);
                    out_h = static_cast<uint32_t>(dims[1]);
                    ok = true;
                }
            }
            env->DeleteLocalRef(jrgba);
        }
    }
    if (jrgba_in) env->DeleteLocalRef(jrgba_in);
    if (jalpha) env->DeleteLocalRef(jalpha);
    if (jdims) env->DeleteLocalRef(jdims);
    if (jfont) env->DeleteLocalRef(jfont);
    if (jtext) env->DeleteLocalRef(jtext);
    if (attached) g_jvm->DetachCurrentThread();
    return ok;
}

// Async-signal-safe crash breadcrumb buffers (written only on owning thread before signals).
char g_crash_path[512] = {};
char g_last_step[512] = {};
char g_last_lc_err[512] = {};

void copy_cstr(char* dst, size_t cap, const char* src) noexcept {
    if (!dst || cap == 0u) return;
    size_t i = 0;
    if (src) {
        for (; i + 1u < cap && src[i] != '\0'; ++i) {
            dst[i] = (src[i] == '\n' || src[i] == '\r') ? ' ' : src[i];
        }
    }
    dst[i] = '\0';
}

size_t cstr_len(const char* s) noexcept {
    size_t n = 0;
    while (s && s[n] != '\0') ++n;
    return n;
}

struct BacktraceState {
    int fd = -1;
    int count = 0;
    const void* self_base = nullptr;
};

_Unwind_Reason_Code dump_frame_cb(_Unwind_Context* ctx, void* arg) {
    auto* st = static_cast<BacktraceState*>(arg);
    if (!st || st->count >= 12) return _URC_END_OF_STACK;
    const uintptr_t pc = _Unwind_GetIP(ctx);
    if (pc == 0u) return _URC_NO_REASON;
    Dl_info info{};
    char line[96] = {};
    int n = 0;
    if (dladdr(reinterpret_cast<const void*>(pc), &info) != 0 && info.dli_fbase != nullptr) {
        const uintptr_t rel = pc - reinterpret_cast<uintptr_t>(info.dli_fbase);
        const bool is_self = (st->self_base != nullptr && info.dli_fbase == st->self_base);
        n = std::snprintf(line, sizeof(line), " %s0x%lx", is_self ? "S:" : "O:",
                          static_cast<unsigned long>(rel));
    } else {
        n = std::snprintf(line, sizeof(line), " P:0x%lx", static_cast<unsigned long>(pc));
    }
    if (n > 0) (void)::write(st->fd, line, static_cast<size_t>(n));
    ++st->count;
    return _URC_NO_REASON;
}

void crash_signal_handler(int sig, siginfo_t* info, void*) {
    if (g_crash_path[0] != '\0') {
        const int fd = ::open(g_crash_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            char hdr[96] = {};
            const int n = std::snprintf(
                hdr, sizeof(hdr), "SIG=%d code=%d addr=%p | ", sig,
                info ? info->si_code : 0, info ? info->si_addr : nullptr);
            if (n > 0) (void)::write(fd, hdr, static_cast<size_t>(n));
            (void)::write(fd, g_last_step, cstr_len(g_last_step));
            if (g_last_lc_err[0] != '\0') {
                const char sep[] = " | LC=";
                (void)::write(fd, sep, sizeof(sep) - 1u);
                (void)::write(fd, g_last_lc_err, cstr_len(g_last_lc_err));
            }
            Dl_info self_info{};
            const void* self_base =
                (dladdr(reinterpret_cast<const void*>(&crash_signal_handler), &self_info) != 0)
                    ? self_info.dli_fbase
                    : nullptr;
            const char bt_sep[] = " | BT:";
            (void)::write(fd, bt_sep, sizeof(bt_sep) - 1u);
            BacktraceState bt{fd, 0, self_base};
            _Unwind_Backtrace(&dump_frame_cb, &bt);
            (void)::close(fd);
        }
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

void install_crash_handlers() {
    static std::once_flag once;
    std::call_once(once, [] {
        struct sigaction sa{};
        sa.sa_sigaction = &crash_signal_handler;
        sa.sa_flags = static_cast<int>(SA_SIGINFO | SA_RESETHAND);
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, nullptr);
        sigaction(SIGABRT, &sa, nullptr);
        sigaction(SIGILL, &sa, nullptr);
        sigaction(SIGBUS, &sa, nullptr);
    });
}

void append_lc_err_tail(char* dst, size_t cap, const char* msg) noexcept {
    if (!dst || cap == 0u || !msg || msg[0] == '\0') return;
    char clean[256] = {};
    copy_cstr(clean, sizeof(clean), msg);
    size_t clen = cstr_len(clean);
    while (clen > 0u && clean[clen - 1u] == ' ') clean[--clen] = '\0';
    if (clen == 0u) return;

    const size_t cur = cstr_len(dst);
    const char sep[] = " ; ";
    const size_t sep_len = cur > 0u ? (sizeof(sep) - 1u) : 0u;
    const size_t need = cur + sep_len + clen;
    if (need + 1u <= cap) {
        if (sep_len > 0u) std::memcpy(dst + cur, sep, sep_len);
        std::memcpy(dst + cur + sep_len, clean, clen + 1u);
        return;
    }
    const size_t keep_max = cap - 1u;
    if (clen >= keep_max) {
        copy_cstr(dst, cap, clean + (clen - keep_max));
        return;
    }
    const size_t avail_old = keep_max - clen - (sizeof(sep) - 1u);
    const size_t old_start = cur > avail_old ? (cur - avail_old) : 0u;
    const size_t old_len = cur - old_start;
    std::memmove(dst, dst + old_start, old_len);
    std::memcpy(dst + old_len, sep, sizeof(sep) - 1u);
    std::memcpy(dst + old_len + (sizeof(sep) - 1u), clean, clen + 1u);
}

#if defined(PROSCENIA_HAS_LEANCLR)
void leanclr_android_log_cb(int32_t level, const char* msg) {
    if (!msg) return;
    // Matches leanclr::host::LogLevel: 0=Debug, 1=Info, 2=Warning, 3=Error, 4=Fatal.
    android_LogPriority prio = ANDROID_LOG_INFO;
    if (level >= 4) prio = ANDROID_LOG_FATAL;
    else if (level == 3) prio = ANDROID_LOG_ERROR;
    else if (level == 2) prio = ANDROID_LOG_WARN;
    else return;
    __android_log_print(prio, kLogTag, "[LeanCLR] %s", msg);
    if (level >= 3) {
        append_lc_err_tail(g_last_lc_err, sizeof(g_last_lc_err), msg);
    }
}
#endif

android_LogPriority to_android_log_level(proscenia::LogLevel lvl) noexcept {
    switch (lvl) {
    case proscenia::LogLevel::Trace:
        return ANDROID_LOG_VERBOSE;
    case proscenia::LogLevel::Debug:
        return ANDROID_LOG_DEBUG;
    case proscenia::LogLevel::Info:
        return ANDROID_LOG_INFO;
    case proscenia::LogLevel::Warning:
        return ANDROID_LOG_WARN;
    case proscenia::LogLevel::Error:
        return ANDROID_LOG_ERROR;
    }
    return ANDROID_LOG_INFO;
}

std::mutex g_log_ring_mu;
std::vector<std::string> g_log_ring;

void push_hud_log(proscenia::LogLevel lvl, std::string_view msg) {
    if (lvl != proscenia::LogLevel::Warning && lvl != proscenia::LogLevel::Error) return;
    std::string line = (lvl == proscenia::LogLevel::Error ? "E: " : "W: ");
    line.reserve(line.size() + std::min<size_t>(msg.size(), 140u));
    for (size_t i = 0; i < msg.size() && i < 140u; ++i) {
        const char ch = msg[i];
        line.push_back((ch == '\n' || ch == '\r') ? ' ' : ch);
    }
    if (msg.size() > 140u) line += "...";
    std::lock_guard<std::mutex> lock(g_log_ring_mu);
    if (!g_log_ring.empty() && g_log_ring.back() == line) return;
    if (g_log_ring.size() >= 6u) {
        g_log_ring.erase(g_log_ring.begin());
    }
    g_log_ring.push_back(std::move(line));
}

std::string format_hud_logs() {
    std::lock_guard<std::mutex> lock(g_log_ring_mu);
    std::string out;
    for (const auto& s : g_log_ring) {
        if (!out.empty()) out.push_back('\n');
        out += s;
    }
    return out;
}

void install_logcat_sink() {
    static std::once_flag once;
    std::call_once(once, [] {
        proscenia::set_log_sink([](proscenia::LogLevel lvl, std::string_view msg) {
            push_hud_log(lvl, msg);
            std::string owned(msg);
            __android_log_print(to_android_log_level(lvl), kLogTag, "%s", owned.c_str());
        });
    });
}

std::string jstring_to_std_string(JNIEnv* env, jstring value) {
    if (!env || !value) {
        return {};
    }
    const char* chars = env->GetStringUTFChars(value, nullptr);
    if (!chars) {
        return {};
    }
    std::string out(chars);
    env->ReleaseStringUTFChars(value, chars);
    return out;
}

struct TouchEvent {
    int32_t action = 0; // 0=down, 1=up, 2=move
    float x = 0.0f;     // top-left pixels
    float y = 0.0f;
};


struct NativePlatformHost {
    proscenia::tyranor::TyranorLaunchIntent intent;
    std::string files_dir;
    std::string cache_dir;
    uint32_t init_width = 1280u;
    uint32_t init_height = 720u;

    std::mutex mu;
    std::condition_variable cv;
    std::condition_variable cv_detached;
    ANativeWindow* pending_window = nullptr;
    bool surface_dirty = false;
    bool detach_requested = false;
    bool detach_ack = true;
    uint32_t req_width = 1280u;
    uint32_t req_height = 720u;
    bool resize_dirty = false;
    bool stop_requested = false;
    bool paused = false;
    std::vector<TouchEvent> touch_queue;

    std::mutex status_mu;
    std::string status_text = "Initializing...";

    pthread_t worker{};
    bool worker_started = false;

    void set_status(std::string text) {
        std::lock_guard<std::mutex> lock(status_mu);
        status_text = std::move(text);
    }

    std::string get_status() {
        std::lock_guard<std::mutex> lock(status_mu);
        return status_text;
    }

    static void* worker_trampoline(void* arg) {
        auto* self = static_cast<NativePlatformHost*>(arg);
        try {
            self->run_loop();
        } catch (const std::exception& ex) {
            const std::string msg = std::string("Native exception: ") + ex.what();
            __android_log_print(ANDROID_LOG_ERROR, kLogTag, "%s", msg.c_str());
            self->set_status(msg);
        } catch (...) {
            const std::string msg = "Native unknown exception";
            __android_log_print(ANDROID_LOG_ERROR, kLogTag, "%s", msg.c_str());
            self->set_status(msg);
        }
        return nullptr;
    }

    void start() {
        // Android bionic default thread stack is 1 MB; LeanCLR + UnityObjectBridge need 8 MB.
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 8u * 1024u * 1024u);
        const int rc = pthread_create(&worker, &attr, &NativePlatformHost::worker_trampoline, this);
        pthread_attr_destroy(&attr);
        if (rc == 0) {
            worker_started = true;
        } else {
            set_status("pthread_create failed: " + std::to_string(rc));
        }
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mu);
            stop_requested = true;
            pending_window = nullptr;
            surface_dirty = true;
            detach_requested = true;
            detach_ack = false;
        }
        cv.notify_all();
        if (worker_started) {
            pthread_join(worker, nullptr);
            worker_started = false;
        }
    }

    void attach_surface(ANativeWindow* win, uint32_t w, uint32_t h) {
        std::lock_guard<std::mutex> lock(mu);
        if (pending_window) {
            ANativeWindow_release(pending_window);
        }
        pending_window = win;
        req_width = w > 0u ? w : req_width;
        req_height = h > 0u ? h : req_height;
        surface_dirty = true;
        detach_requested = false;
        detach_ack = false;
        cv.notify_all();
    }

    void resize_surface(uint32_t w, uint32_t h) {
        if (w == 0u || h == 0u) return;
        std::lock_guard<std::mutex> lock(mu);
        req_width = w;
        req_height = h;
        resize_dirty = true;
        cv.notify_all();
    }

    void detach_surface() {
        std::unique_lock<std::mutex> lock(mu);
        if (pending_window) {
            ANativeWindow_release(pending_window);
            pending_window = nullptr;
        }
        surface_dirty = true;
        detach_requested = true;
        detach_ack = false;
        cv.notify_all();
        cv_detached.wait_for(lock, std::chrono::seconds(2),
                             [this] { return detach_ack || stop_requested; });
    }

    void set_paused(bool p) {
        std::lock_guard<std::mutex> lock(mu);
        paused = p;
        cv.notify_all();
    }

    void push_touch(int32_t action, float x, float y) {
        std::lock_guard<std::mutex> lock(mu);
        if (touch_queue.size() < 64u) {
            touch_queue.push_back(TouchEvent{action, x, y});
        }
    }

    ~NativePlatformHost() {
        stop();
        std::lock_guard<std::mutex> lock(mu);
        if (pending_window) {
            ANativeWindow_release(pending_window);
            pending_window = nullptr;
        }
    }

    void run_loop();
};

void NativePlatformHost::run_loop() {
    install_logcat_sink();
    {
        std::lock_guard<std::mutex> lock(g_log_ring_mu);
        g_log_ring.clear();
    }

    const std::string breadcrumb_path =
        files_dir.empty() ? std::string{} : (files_dir + "/last_boot_step.txt");
    copy_cstr(g_crash_path, sizeof(g_crash_path), breadcrumb_path.c_str());
    g_last_lc_err[0] = '\0';
    install_crash_handlers();
#if defined(PROSCENIA_HAS_LEANCLR)
    proscenia_leanclr_set_log_callback(&leanclr_android_log_cb);
#endif
    std::string prev_crash_step;
    if (!breadcrumb_path.empty()) {
        std::ifstream ifs(breadcrumb_path, std::ios::binary);
        if (ifs) {
            std::getline(ifs, prev_crash_step);
            if (prev_crash_step.rfind("OK:", 0) == 0) {
                prev_crash_step.clear();
            }
        }
    }
    auto write_breadcrumb = [&](const std::string& label) {
        copy_cstr(g_last_step, sizeof(g_last_step), label.c_str());
        if (breadcrumb_path.empty()) return;
        const int fd = ::open(breadcrumb_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            (void)::write(fd, label.data(), label.size());
            (void)::fsync(fd);
            (void)::close(fd);
        }
    };

    auto plan_r = proscenia::tyranor::prepare_launch(intent);
    if (!plan_r) {
        const std::string msg = "Launch rejected: " + plan_r.error().message;
        __android_log_print(ANDROID_LOG_WARN, kLogTag, "%s", msg.c_str());
        set_status(msg);
        return;
    }
    const auto& plan = plan_r.value();
    uint32_t cur_w = init_width > 0u ? init_width : plan.runtime_config.width;
    uint32_t cur_h = init_height > 0u ? init_height : plan.runtime_config.height;

    ANativeWindow* active_window = nullptr;
#if defined(PROSCENIA_HAS_GLES)
    proscenia::EglGlesRenderBackend renderer;
    bool render_ready = false;
    std::string render_status = "gles3 uninitialized";
    proscenia::TextureHandle splash_tex = proscenia::kNullTextureHandle;
    if (auto r = renderer.initialize(cur_w, cur_h); r) {
        render_ready = true;
        render_status = "gles3 ready";
        std::vector<uint8_t> pixels(16u * 16u * 4u, 255u);
        for (uint32_t y = 0; y < 16u; ++y) {
            for (uint32_t x = 0; x < 16u; ++x) {
                const size_t off = (static_cast<size_t>(y) * 16u + x) * 4u;
                pixels[off + 0u] = static_cast<uint8_t>(48u + x * 10u);
                pixels[off + 1u] = static_cast<uint8_t>(112u + y * 6u);
                pixels[off + 2u] = 220u;
                pixels[off + 3u] = 210u;
            }
        }
        if (auto tr = renderer.create_texture_rgba8(16u, 16u, pixels); tr) {
            splash_tex = tr.value();
        }
    } else {
        render_status = "gles3 failed: " + r.error().message;
        __android_log_print(ANDROID_LOG_WARN, kLogTag, "%s", render_status.c_str());
    }
#else
    std::string render_status = "gles3 disabled";
#endif

#if defined(PROSCENIA_HAS_AAUDIO)
    proscenia::AAudioBackend audio;
    bool audio_ready = false;
    std::string audio_status = "aaudio disabled";
    if (plan.settings.silent) {
        audio_status = "aaudio muted";
    } else if (auto ar = audio.initialize(); ar) {
        audio_ready = true;
        audio_status = "aaudio ready";
    } else {
        audio_status = "aaudio failed: " + ar.error().message;
        __android_log_print(ANDROID_LOG_WARN, kLogTag, "%s", audio_status.c_str());
    }
#else
    std::string audio_status = "aaudio disabled";
#endif

    // Script runtime state (strictly behind C11 script ABI).
    std::string vm_status = "not compiled";
    std::string boot_detail;
    proscenia_script_host_t* script_host = nullptr;
    std::unique_ptr<proscenia::Runtime> runtime;
    std::unique_ptr<proscenia::AssetDatabase> assets;
    std::unique_ptr<proscenia::UnityObjectBridge> obj_bridge;
    proscenia_vm_method_t m_sleep = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_method_t m_sync_exec = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_method_t m_aw_upd = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_method_t m_aw_eof = PROSCENIA_VM_HANDLE_NULL;
    bool game_booted = false;
    size_t scene_gos = 0;
    size_t init_invoked = 0;
    size_t init_total = 0;

    std::unique_ptr<proscenia::PlayerFrameRenderer> frame_renderer;
    uint32_t game_w = static_cast<uint32_t>(std::clamp(plan.settings.width, 160, 4096));
    uint32_t game_h = static_cast<uint32_t>(std::clamp(plan.settings.height, 160, 4096));
    std::atomic<int32_t> pending_game_w{0};
    std::atomic<int32_t> pending_game_h{0};
    proscenia::TextureHandle game_rt = proscenia::kNullTextureHandle;
    uint32_t game_rt_w = 0;
    uint32_t game_rt_h = 0;
    proscenia::Rect present_rect{0.0f, 0.0f, static_cast<float>(std::max<uint32_t>(1u, cur_w)),
                                 static_cast<float>(std::max<uint32_t>(1u, cur_h))};
    std::unordered_set<std::string> registered_fonts;
    std::string active_bcl_dir = plan.settings.bcl_dir;
    std::string last_diag_err;
    uint64_t tex_uploaded = 0;
    uint64_t tex_failed = 0;
    uint64_t spr_quads_last = 0;
    uint64_t mesh_draws_last = 0;
    uint64_t ui_quads_last = 0;
    uint64_t txt_quads_last = 0;
    size_t canvas_count_last = 0;
    uint64_t click_count = 0;
    float fps_est = 0.0f;

    struct ActiveAudioStream {
        uint64_t voice_id = 0;
        const proscenia::NativeAssetObject* clip = nullptr;
        uint32_t channels = 2;
        uint32_t sample_rate = 48000;
        bool loop = false;
#if defined(PROSCENIA_HAS_STB_VORBIS)
        std::shared_ptr<std::vector<uint8_t>> ogg_buf;
        stb_vorbis* vorbis = nullptr;
#endif
    };
    struct CachedClipAudio {
        bool valid = false;
        bool is_pcm = false;
        bool is_vorbis_stream = false;
        uint32_t sample_rate = 44100;
        uint32_t channels = 1;
        double duration_sec = 0.0;
        std::vector<float> pcm; // Interleaved float32 PCM when is_pcm == true.
        std::shared_ptr<std::vector<uint8_t>> ogg_buf; // Rebuilt Ogg when is_vorbis_stream == true.
        std::vector<float> envelope; // Per-packet [0..1] energy envelope for headerless Vorbis.
        double env_rate = 0.0;       // Packets per second.
    };
    std::unordered_map<std::string, CachedClipAudio> clip_audio_cache;
    std::unordered_map<std::string, CachedClipAudio> vorbis_stream_cache;
    std::unordered_map<uint32_t, std::vector<uint8_t>> vorbis_setup_cache;
    std::unordered_set<uint32_t> logged_missing_vorbis_crcs;
    bool vorbis_headers_loaded = false;
    auto load_vorbis_headers = [&]() {
        if (vorbis_headers_loaded) return;
        vorbis_headers_loaded = true;
        const std::string data_dir_str = assets ? assets->data_dir() : std::string{};
        const std::vector<std::string> dirs = {
            files_dir.empty() ? std::string{} : (files_dir + "/vorbis_headers"),
            data_dir_str.empty() ? std::string{} : (data_dir_str + "/vorbis_headers"),
        };
        for (const auto& dir : dirs) {
            if (dir.empty()) continue;
            std::error_code ec;
            if (!fs::is_directory(dir, ec) || ec) continue;
            for (const auto& ent : fs::directory_iterator(dir, ec)) {
                if (ec || !ent.is_regular_file() || ent.path().extension() != ".bin") continue;
                const std::string stem = ent.path().stem().string();
                char* endp = nullptr;
                const unsigned long crc = std::strtoul(stem.c_str(), &endp, 16);
                if (!endp || *endp != '\0') continue;
                if (auto hr = proscenia::read_file_bytes(ent.path().string(), 1024u * 1024u); hr) {
                    vorbis_setup_cache.emplace(static_cast<uint32_t>(crc), std::move(hr.value()));
                }
            }
        }
    };
    auto get_or_decode_clip =
        [&](const proscenia::NativeAssetObject& clip) -> const CachedClipAudio* {
        if (!assets || clip.audio_resource_source.empty() || clip.audio_resource_size == 0u) {
            return nullptr;
        }
        const std::string ckey = clip.audio_source_file_key + "#" + std::to_string(clip.path_id);
        if (auto it = vorbis_stream_cache.find(ckey); it != vorbis_stream_cache.end()) {
            return it->second.valid ? &it->second : nullptr;
        }
        if (auto it = clip_audio_cache.find(ckey); it != clip_audio_cache.end()) {
            return it->second.valid ? &it->second : nullptr;
        }
        if (clip_audio_cache.size() >= 64u) {
            clip_audio_cache.clear();
        }
        CachedClipAudio entry{};
        auto slice_r = assets->read_stream_slice(
            clip.audio_resource_source, clip.audio_resource_offset, clip.audio_resource_size);
        if (!slice_r) {
            clip_audio_cache.emplace(ckey, std::move(entry));
            return nullptr;
        }
        auto bank_r = proscenia::Fsb5Bank::parse(slice_r.value());
        if (!bank_r || bank_r.value().samples.empty()) {
            clip_audio_cache.emplace(ckey, std::move(entry));
            return nullptr;
        }
        const auto& bank = bank_r.value();
        const auto& sample = bank.samples[0];
        const uint64_t p_off = bank.data_section_offset + sample.data_offset;
        if (p_off + sample.data_size > slice_r.value().size()) {
            clip_audio_cache.emplace(ckey, std::move(entry));
            return nullptr;
        }
        const std::span<const uint8_t> payload(slice_r.value().data() + p_off,
                                               static_cast<size_t>(sample.data_size));
        entry.sample_rate = sample.frequency > 0u
                                ? sample.frequency
                                : static_cast<uint32_t>(std::max(1, clip.audio_frequency));
        entry.channels = sample.channels > 0u
                             ? sample.channels
                             : static_cast<uint32_t>(std::max(1, clip.audio_channels));
        entry.duration_sec = clip.audio_length > 0.0f
                                 ? static_cast<double>(clip.audio_length)
                                 : (entry.sample_rate > 0u
                                        ? static_cast<double>(sample.samples) /
                                              static_cast<double>(entry.sample_rate)
                                        : 0.0);

        if (bank.mode == proscenia::Fsb5Mode::Pcm16) {
            const size_t n = payload.size() / 2u;
            entry.pcm.resize(n);
            for (size_t i = 0; i < n; ++i) {
                int16_t s = 0;
                std::memcpy(&s, payload.data() + i * 2u, 2u);
                entry.pcm[i] = static_cast<float>(s) / 32768.0f;
            }
            entry.is_pcm = !entry.pcm.empty();
            entry.valid = entry.is_pcm;
        } else if (bank.mode == proscenia::Fsb5Mode::Pcm8) {
            entry.pcm.resize(payload.size());
            for (size_t i = 0; i < payload.size(); ++i) {
                entry.pcm[i] = (static_cast<float>(payload[i]) - 128.0f) / 128.0f;
            }
            entry.is_pcm = !entry.pcm.empty();
            entry.valid = entry.is_pcm;
        } else if (bank.mode == proscenia::Fsb5Mode::PcmFloat) {
            const size_t n = payload.size() / 4u;
            entry.pcm.resize(n);
            std::memcpy(entry.pcm.data(), payload.data(), n * 4u);
            entry.is_pcm = !entry.pcm.empty();
            entry.valid = entry.is_pcm;
        } else if (bank.mode == proscenia::Fsb5Mode::Vorbis) {
#if defined(PROSCENIA_HAS_STB_VORBIS)
            if (sample.has_vorbis_meta) {
                load_vorbis_headers();
                std::span<const uint8_t> setup_header;
                if (auto hit = vorbis_setup_cache.find(sample.vorbis_crc32);
                    hit != vorbis_setup_cache.end()) {
                    setup_header = hit->second;
                } else if (auto builtin = proscenia::lookup_builtin_fsb5_vorbis_setup_header(
                               sample.vorbis_crc32);
                           builtin.has_value()) {
                    setup_header = builtin.value();
                }
                if (!setup_header.empty()) {
                    if (auto ogg_r = proscenia::rebuild_fsb5_vorbis_to_ogg(sample, payload,
                                                                           setup_header);
                        ogg_r) {
                        constexpr uint64_t kStreamThresholdBytes = 256u * 1024u;
                        if (payload.size() > kStreamThresholdBytes) {
                            if (vorbis_stream_cache.size() >= 4u) {
                                vorbis_stream_cache.clear();
                            }
                            entry.ogg_buf =
                                std::make_shared<std::vector<uint8_t>>(std::move(ogg_r.value()));
                            entry.is_vorbis_stream = true;
                            entry.valid = true;
                            auto [ins_it, inserted] =
                                vorbis_stream_cache.emplace(ckey, std::move(entry));
                            (void)inserted;
                            return ins_it->second.valid ? &ins_it->second : nullptr;
                        }
                        int ch = 0;
                        int rate = 0;
                        short* pcm16 = nullptr;
                        const int frames = stb_vorbis_decode_memory(
                            ogg_r.value().data(), static_cast<int>(ogg_r.value().size()), &ch,
                            &rate, &pcm16);
                        if (frames > 0 && pcm16 && ch > 0 && rate > 0) {
                            const size_t n = static_cast<size_t>(frames) * static_cast<size_t>(ch);
                            entry.sample_rate = static_cast<uint32_t>(rate);
                            entry.channels = static_cast<uint32_t>(ch);
                            entry.pcm.resize(n);
                            for (size_t i = 0; i < n; ++i) {
                                entry.pcm[i] = static_cast<float>(pcm16[i]) / 32768.0f;
                            }
                            entry.is_pcm = true;
                            entry.valid = true;
                        }
                        std::free(pcm16);
                    }
                } else if (logged_missing_vorbis_crcs.insert(sample.vorbis_crc32).second) {
                    __android_log_print(
                        ANDROID_LOG_WARN, kLogTag,
                        "[AUDIO] missing Vorbis setup header crc=0x%08x for '%s' (headers=%zu)",
                        sample.vorbis_crc32, clip.name_utf8.c_str(), vorbis_setup_cache.size());
                }
            }
#endif
            if (!entry.valid && entry.duration_sec > 0.0) {
                // Derive a syllable energy envelope from FSB5 Vorbis VBR uint16_t packet lengths
                // when no external setup header exists.
                std::vector<float> pkt_sizes;
                size_t pos = 0;
                while (pos + 2u <= payload.size()) {
                    const uint32_t len = static_cast<uint32_t>(payload[pos]) |
                                         (static_cast<uint32_t>(payload[pos + 1u]) << 8u);
                    if (len == 0u) break;
                    pos += 2u;
                    if (pos + len > payload.size()) break;
                    pkt_sizes.push_back(static_cast<float>(len));
                    pos += len;
                }
                if (pkt_sizes.size() >= 2u) {
                    std::vector<float> sorted = pkt_sizes;
                    std::sort(sorted.begin(), sorted.end());
                    const float p10 = sorted[static_cast<size_t>(sorted.size() * 10u / 100u)];
                    const float p95 =
                        sorted[std::min(sorted.size() - 1u, sorted.size() * 95u / 100u)];
                    const float floor_sz = std::clamp(p10, 24.0f, 64.0f);
                    const float span = std::max(80.0f, p95 - floor_sz);
                    std::vector<float> raw_env(pkt_sizes.size(), 0.0f);
                    for (size_t i = 0; i < pkt_sizes.size(); ++i) {
                        raw_env[i] = (pkt_sizes[i] <= floor_sz + 8.0f)
                                         ? 0.0f
                                         : std::clamp((pkt_sizes[i] - floor_sz) / span, 0.0f, 1.0f);
                    }
                    entry.envelope.resize(raw_env.size());
                    for (size_t i = 0; i < raw_env.size(); ++i) {
                        const float prev = (i > 0u) ? raw_env[i - 1u] : raw_env[i];
                        const float next = (i + 1u < raw_env.size()) ? raw_env[i + 1u] : raw_env[i];
                        entry.envelope[i] = 0.25f * prev + 0.5f * raw_env[i] + 0.25f * next;
                    }
                    entry.env_rate =
                        static_cast<double>(entry.envelope.size()) / entry.duration_sec;
                    entry.valid = true;
                }
            }
        }
        auto [ins_it, inserted] = clip_audio_cache.emplace(ckey, std::move(entry));
        (void)inserted;
        return ins_it->second.valid ? &ins_it->second : nullptr;
    };
    std::unordered_map<int32_t, uint64_t> source_voices;
    std::unordered_map<int32_t, std::vector<uint64_t>> source_oneshot_voices;
#if defined(PROSCENIA_HAS_AAUDIO)
    constexpr size_t kMaxOneshotVoicesPerSource = 16u;
    auto record_oneshot_voice = [&](int32_t src_id, uint64_t vid) {
        if (src_id == 0 || vid == 0u) return;
        auto& vec = source_oneshot_voices[src_id];
        if (vec.size() >= kMaxOneshotVoicesPerSource) vec.erase(vec.begin());
        vec.push_back(vid);
    };
#endif
    std::unordered_map<int32_t, ActiveAudioStream> active_streams;
    int32_t next_oneshot_stream_id = -1;
    std::vector<float> stream_scratch;
    uint64_t audio_play_events = 0;
    uint64_t audio_voices_started = 0;
    auto close_active_stream = [&](ActiveAudioStream& st) {
#if defined(PROSCENIA_HAS_AAUDIO)
        if (audio_ready && st.voice_id != 0u) {
            audio.stop_voice(st.voice_id);
        }
#endif
        st.voice_id = 0u;
#if defined(PROSCENIA_HAS_STB_VORBIS)
        if (st.vorbis) {
            stb_vorbis_close(st.vorbis);
            st.vorbis = nullptr;
        }
        st.ogg_buf.reset();
#endif
    };
    int64_t frame_idx = 0;

#if defined(PROSCENIA_HAS_LEANCLR)
    if (plan.probe.support != proscenia::PlayerSupportStatus::SupportedTarget) {
        vm_status = "unsupported target: " + plan.probe.summary;
    } else {
        auto boot_step = [&](const std::string& label) {
            write_breadcrumb(label);
            __android_log_print(ANDROID_LOG_INFO, kLogTag, "BOOT step: %s", label.c_str());
            std::string s = std::string("Booting LeanCLR (") +
                            (plan.runtime_config.forbid_jit ? "no-JIT" : "JIT-allowed") +
                            ")...\n" + plan.probe.summary;
            if (!prev_crash_step.empty()) {
                s += "\nPrev crash step: " + prev_crash_step;
            }
            s += "\nStep: " + label;
            set_status(std::move(s));
        };
        boot_step("create_host");
        char err_buf[2048] = {};
        proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
        const auto* desc = proscenia_leanclr_backend_descriptor();
        if (!desc || desc->create_host(&script_host, &err) != PROSCENIA_SCRIPT_OK || !script_host) {
            vm_status = "create_host failed: " + std::string(err_buf);
            __android_log_print(ANDROID_LOG_ERROR, kLogTag, "%s", vm_status.c_str());
        } else {
            runtime = std::make_unique<proscenia::Runtime>(script_host);
            proscenia::RuntimeConfig rcfg = plan.runtime_config;
            if (rcfg.bcl_dir.empty() && !files_dir.empty()) {
                const std::string bundled_bcl = files_dir + "/bcl/mono-4.5";
                std::error_code ec;
                if (fs::is_regular_file(bundled_bcl + "/mscorlib.dll", ec) && !ec) {
                    rcfg.bcl_dir = bundled_bcl;
                    active_bcl_dir = bundled_bcl + " (bundled)";
                    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                                        "Using bundled Mono BCL: %s", bundled_bcl.c_str());
                }
            }
            rcfg.width = cur_w;
            rcfg.height = cur_h;
            rcfg.forbid_jit = plan.runtime_config.forbid_jit;
            boot_step("runtime.initialize");
            if (auto ir = runtime->initialize(rcfg); !ir) {
                vm_status = "runtime init failed: " + ir.error().message;
                __android_log_print(ANDROID_LOG_ERROR, kLogTag, "%s", vm_status.c_str());
                runtime.reset();
                script_host->vtable->destroy(script_host);
                script_host = nullptr;
            } else {
                boot_step("load_global_indices");
                assets = std::make_unique<proscenia::AssetDatabase>(rcfg.game_data_dir);
                if (auto gi = assets->load_global_indices(); !gi) {
                    __android_log_print(ANDROID_LOG_WARN, kLogTag,
                                        "load_global_indices skipped: %s",
                                        gi.error().message.c_str());
                }
                if (!cache_dir.empty()) {
                    std::error_code fec;
                    for (const auto& entry : fs::directory_iterator(assets->data_dir(), fec)) {
                        if (fec || !entry.is_regular_file()) continue;
                        const std::string fname = entry.path().filename().string();
                        if (!fname.ends_with(".assets")) continue;
                        auto sf_r = assets->load_file(fname);
                        if (!sf_r) continue;
                        const auto* sf = sf_r.value();
                        for (const auto& obj : sf->file.objects) {
                            if (obj.class_id != 128) continue;
                            auto pl_r = sf->file.object_payload(sf->raw_bytes, obj);
                            if (!pl_r) continue;
                            auto fr =
                                proscenia::decode_font(pl_r.value(), sf->file.header.big_endian);
                            if (!fr || fr.value().font_data.empty()) continue;
                            const auto& fa = fr.value();
                            const std::string k = normalize_font_key(fa.name);
                            if (!k.empty() && !registered_fonts.contains(k) &&
                                register_embedded_font_android(k, fa.font_data, cache_dir)) {
                                registered_fonts.insert(k);
                                for (const auto& fn : fa.font_names) {
                                    const std::string ak = normalize_font_key(fn);
                                    if (!ak.empty() && !registered_fonts.contains(ak) &&
                                        register_embedded_font_android(ak, fa.font_data,
                                                                       cache_dir)) {
                                        registered_fonts.insert(ak);
                                    }
                                }
                            }
                        }
                    }
                    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                                        "Registered %zu embedded font keys",
                                        registered_fonts.size());
                }
                auto load_asm = [&](const std::string& name) -> proscenia_vm_assembly_t {
                    proscenia_vm_assembly_t h = PROSCENIA_VM_HANDLE_NULL;
                    err_buf[0] = '\0';
                    if (script_host->vtable->load_assembly_bytes(script_host, name.c_str(), nullptr,
                                                                 0, &h, &err) ==
                        PROSCENIA_SCRIPT_OK) {
                        runtime->register_loaded_assembly(name, h);
                        return h;
                    }
                    return PROSCENIA_VM_HANDLE_NULL;
                };
                boot_step("load CoreModule + mscorlib");
                const auto asm_core = load_asm("UnityEngine.CoreModule");
                const auto asm_mscorlib = load_asm("mscorlib");

                obj_bridge = std::make_unique<proscenia::UnityObjectBridge>();
#if defined(PROSCENIA_HAS_AAUDIO)
                if (audio_ready) {
                    obj_bridge->set_audio_backend(&audio);
                }
#endif
                obj_bridge->set_screen_size(static_cast<int32_t>(game_w),
                                            static_cast<int32_t>(game_h));
                obj_bridge->set_screen_mode_callback(
                    [&](int32_t req_w, int32_t req_h, int32_t fs_mode) {
                        __android_log_print(ANDROID_LOG_INFO, kLogTag,
                                            "[SCREEN] SetResolution %dx%d mode=%d", req_w, req_h,
                                            fs_mode);
                        if (req_w >= 160 && req_h >= 160) {
                            pending_game_w.store(std::clamp(req_w, 160, 4096),
                                                 std::memory_order_relaxed);
                            pending_game_h.store(std::clamp(req_h, 160, 4096),
                                                 std::memory_order_relaxed);
                        }
                    });
                if (!files_dir.empty() && !cache_dir.empty()) {
                    obj_bridge->set_storage_dirs(files_dir + "/persistent", cache_dir);
                }
                boot_step("register_icalls (core=" +
                          std::to_string(asm_core != PROSCENIA_VM_HANDLE_NULL ? 1 : 0) +
                          ",mscorlib=" +
                          std::to_string(asm_mscorlib != PROSCENIA_VM_HANDLE_NULL ? 1 : 0) + ")");
                if (auto br = obj_bridge->register_icalls(script_host, assets.get(), asm_core);
                    !br) {
                    vm_status = "UnityObjectBridge failed: " + br.error().message;
                    __android_log_print(ANDROID_LOG_ERROR, kLogTag, "%s", vm_status.c_str());
                } else {
                    proscenia_leanclr_set_image_decoder(&proscenia::decode_image_rgba8_strided);
                    obj_bridge->set_texture_bound_callback(
                        [&](const proscenia::NativeAssetObject& mat, int32_t name_id,
                            const proscenia::NativeAssetObject& tex) {
                            if (frame_renderer) {
                                frame_renderer->enqueue_texture(proscenia::BoundTextureRequest{
                                    tex.file_key, tex.path_id, name_id,
                                    (mat.instance_id != 0) ? &mat : nullptr,
                                    tex.rt_width, tex.rt_height, tex.name_utf8,
                                    (tex.instance_id != 0) ? &tex : nullptr});
                            }
                        });
                    obj_bridge->set_audio_sample_read_callback(
                        [&](const proscenia::NativeAssetObject& clip, uint64_t offset_frames,
                            uint32_t count, int32_t channel, float* out_samples) -> bool {
                            const auto* entry = get_or_decode_clip(clip);
                            if (!entry || !out_samples || count == 0u) return false;
                            if (entry->is_pcm) {
                                const uint32_t ch = entry->channels > 0u ? entry->channels : 1u;
                                const uint64_t total_frames = entry->pcm.size() / ch;
                                const uint32_t c_idx =
                                    (channel >= 0 && static_cast<uint32_t>(channel) < ch)
                                        ? static_cast<uint32_t>(channel)
                                        : 0u;
                                for (uint32_t i = 0; i < count; ++i) {
                                    const uint64_t fi = offset_frames + i;
                                    out_samples[i] =
                                        (fi < total_frames) ? entry->pcm[fi * ch + c_idx] : 0.0f;
                                }
                                return true;
                            }
                            if (!entry->envelope.empty() && entry->env_rate > 0.0 &&
                                entry->sample_rate > 0u) {
                                constexpr double kTwoPi = 6.283185307179586;
                                const double inv_sr = 1.0 / static_cast<double>(entry->sample_rate);
                                const size_t max_idx = entry->envelope.size() - 1u;
                                for (uint32_t i = 0; i < count; ++i) {
                                    const double t =
                                        static_cast<double>(offset_frames + i) * inv_sr;
                                    const double p = t * entry->env_rate;
                                    if (p < 0.0 || p >= static_cast<double>(entry->envelope.size())) {
                                        out_samples[i] = 0.0f;
                                        continue;
                                    }
                                    const size_t i0 = static_cast<size_t>(p);
                                    const size_t i1 = std::min(i0 + 1u, max_idx);
                                    const float frac = static_cast<float>(p - static_cast<double>(i0));
                                    const float env = entry->envelope[i0] * (1.0f - frac) +
                                                      entry->envelope[i1] * frac;
                                    const double carrier =
                                        0.72 * std::sin(kTwoPi * 220.0 * t) +
                                        0.28 * std::sin(kTwoPi * 440.0 * t);
                                    out_samples[i] = env * 0.5f * static_cast<float>(carrier);
                                }
                                return true;
                            }
                            return false;
                        });
                    obj_bridge->set_audio_play_callback(
                        [&](const proscenia::NativeAssetObject& src,
                            const proscenia::NativeAssetObject& clip, bool loop, float volume,
                            bool one_shot) {
                            ++audio_play_events;
#if defined(PROSCENIA_HAS_AAUDIO)
                            if (audio_ready && clip.file_key.empty() && clip.audio_is_stream &&
                                clip.audio_frequency > 0 && clip.audio_channels > 0) {
                                if (!one_shot) {
                                    if (auto prev = active_streams.find(src.instance_id);
                                        prev != active_streams.end()) {
                                        close_active_stream(prev->second);
                                        active_streams.erase(prev);
                                    }
                                }
                                const float gain =
                                    plan.settings.silent ? 0.0f : std::clamp(volume, 0.0f, 1.0f);
                                auto vr = audio.create_pcm_stream(
                                    static_cast<uint32_t>(clip.audio_frequency),
                                    static_cast<uint32_t>(clip.audio_channels), gain);
                                if (vr && vr.value() != 0u && src.instance_id != 0) {
                                    ActiveAudioStream st{};
                                    st.voice_id = vr.value();
                                    st.clip = &clip;
                                    st.channels = static_cast<uint32_t>(clip.audio_channels);
                                    st.sample_rate = static_cast<uint32_t>(clip.audio_frequency);
                                    st.loop = loop;
                                    active_streams[src.instance_id] = std::move(st);
                                }
                            } else if (audio_ready) {
                                const auto* entry = get_or_decode_clip(clip);
                                if (!entry) return;
#if defined(PROSCENIA_HAS_STB_VORBIS)
                                if (entry->is_vorbis_stream && entry->ogg_buf &&
                                    !entry->ogg_buf->empty()) {
                                    if (!one_shot) {
                                        if (auto prev = active_streams.find(src.instance_id);
                                            prev != active_streams.end()) {
                                            close_active_stream(prev->second);
                                            active_streams.erase(prev);
                                        }
                                    }
                                    int verr = 0;
                                    stb_vorbis* vb = stb_vorbis_open_memory(
                                        entry->ogg_buf->data(),
                                        static_cast<int>(entry->ogg_buf->size()), &verr, nullptr);
                                    if (!vb) {
                                        __android_log_print(
                                            ANDROID_LOG_WARN, kLogTag,
                                            "[AUDIO] stb_vorbis_open_memory failed err=%d '%s'",
                                            verr, clip.name_utf8.c_str());
                                        return;
                                    }
                                    const float gain = plan.settings.silent
                                                           ? 0.0f
                                                           : std::clamp(volume, 0.0f, 1.0f);
                                    auto vr = audio.create_pcm_stream(entry->sample_rate,
                                                                      entry->channels, gain);
                                    if (!vr || vr.value() == 0u) {
                                        stb_vorbis_close(vb);
                                        return;
                                    }
                                    const int32_t key =
                                        (!one_shot && src.instance_id != 0)
                                            ? src.instance_id
                                            : next_oneshot_stream_id--;
                                    ActiveAudioStream st{};
                                    st.voice_id = vr.value();
                                    st.clip = &clip;
                                    st.channels = entry->channels;
                                    st.sample_rate = entry->sample_rate;
                                    st.loop = loop;
                                    st.ogg_buf = entry->ogg_buf;
                                    st.vorbis = vb;
                                    // Pre-fill initial chunks so AAudio starts seamlessly.
                                    stream_scratch.resize(static_cast<size_t>(4096u) *
                                                          st.channels);
                                    for (int k = 0; k < 4; ++k) {
                                        if (audio.stream_free_frames(st.voice_id) < 4096u) break;
                                        int got = stb_vorbis_get_samples_float_interleaved(
                                            st.vorbis, static_cast<int>(st.channels),
                                            stream_scratch.data(),
                                            static_cast<int>(stream_scratch.size()));
                                        if (got <= 0 && st.loop) {
                                            stb_vorbis_seek_start(st.vorbis);
                                            got = stb_vorbis_get_samples_float_interleaved(
                                                st.vorbis, static_cast<int>(st.channels),
                                                stream_scratch.data(),
                                                static_cast<int>(stream_scratch.size()));
                                        }
                                        if (got <= 0) break;
                                        audio.push_pcm_stream_f32(
                                            st.voice_id,
                                            std::span<const float>(
                                                stream_scratch.data(),
                                                static_cast<size_t>(got) * st.channels));
                                    }
                                    active_streams[key] = std::move(st);
                                    if (audio_voices_started < 12u) {
                                        __android_log_print(
                                            ANDROID_LOG_INFO, kLogTag,
                                            "[AUDIO] stream started '%s' rate=%u ch=%u loop=%d gain=%.2f",
                                            clip.name_utf8.c_str(), entry->sample_rate,
                                            entry->channels, loop ? 1 : 0, gain);
                                    }
                                    ++audio_voices_started;
                                    return;
                                }
#endif
                                if (entry->is_pcm && !entry->pcm.empty()) {
                                    if (!one_shot) {
                                        if (auto prev = source_voices.find(src.instance_id);
                                            prev != source_voices.end()) {
                                            audio.stop_voice(prev->second);
                                            source_voices.erase(prev);
                                        }
                                    }
                                    std::vector<int16_t> s16(entry->pcm.size());
                                    for (size_t i = 0; i < entry->pcm.size(); ++i) {
                                        const float clamped =
                                            std::clamp(entry->pcm[i], -1.0f, 1.0f);
                                        s16[i] = static_cast<int16_t>(clamped * 32767.0f);
                                    }
                                    proscenia::PcmAudioBuffer buf{};
                                    buf.sample_rate = entry->sample_rate;
                                    buf.channels = entry->channels;
                                    buf.samples = s16;
                                    buf.loop = loop;
                                    buf.gain = plan.settings.silent
                                                   ? 0.0f
                                                   : std::clamp(volume, 0.0f, 1.0f);
                                    if (auto vr = audio.play_pcm_s16(buf); vr && vr.value() != 0u) {
                                        if (src.instance_id != 0) {
                                            if (!one_shot) {
                                                source_voices[src.instance_id] = vr.value();
                                            } else {
                                                record_oneshot_voice(src.instance_id, vr.value());
                                            }
                                        }
                                        if (audio_voices_started < 12u) {
                                            __android_log_print(
                                                ANDROID_LOG_INFO, kLogTag,
                                                "[AUDIO] pcm started '%s' rate=%u ch=%u frames=%zu loop=%d gain=%.2f",
                                                clip.name_utf8.c_str(), entry->sample_rate,
                                                entry->channels,
                                                entry->pcm.size() / std::max<uint32_t>(1u, entry->channels),
                                                loop ? 1 : 0, buf.gain);
                                        }
                                        ++audio_voices_started;
                                    }
                                }
                            }
#else
                            (void)src;
                            (void)clip;
                            (void)loop;
                            (void)volume;
                            (void)one_shot;
#endif
                        });
                    obj_bridge->set_audio_stop_callback(
                        [&](const proscenia::NativeAssetObject& src) {
#if defined(PROSCENIA_HAS_AAUDIO)
                            if (auto it = source_voices.find(src.instance_id);
                                it != source_voices.end()) {
                                audio.stop_voice(it->second);
                                source_voices.erase(it);
                            }
                            if (auto it = source_oneshot_voices.find(src.instance_id);
                                it != source_oneshot_voices.end()) {
                                for (uint64_t vid : it->second) audio.stop_voice(vid);
                                source_oneshot_voices.erase(it);
                            }
                            if (auto it = active_streams.find(src.instance_id);
                                it != active_streams.end()) {
                                close_active_stream(it->second);
                                active_streams.erase(it);
                            }
#else
                            (void)src;
#endif
                        });
                    obj_bridge->set_audio_volume_callback(
                        [&](const proscenia::NativeAssetObject& src, float volume) {
#if defined(PROSCENIA_HAS_AAUDIO)
                            const float gain =
                                plan.settings.silent ? 0.0f : std::clamp(volume, 0.0f, 1.0f);
                            if (auto it = source_voices.find(src.instance_id);
                                it != source_voices.end()) {
                                audio.set_voice_gain(it->second, gain);
                            }
                            if (auto it = source_oneshot_voices.find(src.instance_id);
                                it != source_oneshot_voices.end()) {
                                for (uint64_t vid : it->second) audio.set_voice_gain(vid, gain);
                            }
                            if (auto it = active_streams.find(src.instance_id);
                                it != active_streams.end()) {
                                audio.set_voice_gain(it->second.voice_id, gain);
                            }
#else
                            (void)src;
                            (void)volume;
#endif
                        });

                    // Initialize UnitySynchronizationContext, Awaitable, and cooperative Thread.Sleep.
                    boot_step("sync_ctx:find");
                    proscenia_vm_class_t cls_sync = PROSCENIA_VM_HANDLE_NULL;
                    proscenia_vm_method_t m_sync_init = PROSCENIA_VM_HANDLE_NULL;
                    if (asm_core != PROSCENIA_VM_HANDLE_NULL &&
                        script_host->vtable->find_class(
                            script_host, asm_core, "UnityEngine", "UnitySynchronizationContext",
                            &cls_sync) == PROSCENIA_SCRIPT_OK) {
                        if (script_host->vtable->find_method(
                                script_host, cls_sync, "InitializeSynchronizationContext", 0u,
                                &m_sync_init) == PROSCENIA_SCRIPT_OK) {
                            boot_step("sync_ctx:init");
                            (void)script_host->vtable->invoke_method(
                                script_host, m_sync_init, PROSCENIA_VM_HANDLE_NULL, 0u, nullptr,
                                nullptr, &err);
                        }
                        (void)script_host->vtable->find_method(script_host, cls_sync,
                                                               "ExecuteTasks", 0u, &m_sync_exec);
                    }
                    boot_step("awaitable:init");
                    proscenia_vm_class_t cls_sc = PROSCENIA_VM_HANDLE_NULL;
                    proscenia_vm_class_t cls_aw = PROSCENIA_VM_HANDLE_NULL;
                    proscenia_vm_method_t m_cur = PROSCENIA_VM_HANDLE_NULL;
                    proscenia_vm_method_t m_set_sc = PROSCENIA_VM_HANDLE_NULL;
                    if (asm_mscorlib != PROSCENIA_VM_HANDLE_NULL &&
                        asm_core != PROSCENIA_VM_HANDLE_NULL &&
                        script_host->vtable->find_class(script_host, asm_mscorlib,
                                                        "System.Threading",
                                                        "SynchronizationContext",
                                                        &cls_sc) == PROSCENIA_SCRIPT_OK &&
                        script_host->vtable->find_method(script_host, cls_sc, "get_Current", 0u,
                                                         &m_cur) == PROSCENIA_SCRIPT_OK &&
                        script_host->vtable->find_class(script_host, asm_core, "UnityEngine",
                                                        "Awaitable",
                                                        &cls_aw) == PROSCENIA_SCRIPT_OK) {
                        (void)script_host->vtable->find_method(script_host, cls_aw, "OnUpdate", 0u,
                                                               &m_aw_upd);
                        (void)script_host->vtable->find_method(script_host, cls_aw, "OnEndOfFrame",
                                                               0u, &m_aw_eof);
                        if (script_host->vtable->find_method(script_host, cls_aw,
                                                             "SetSynchronizationContext", 1u,
                                                             &m_set_sc) == PROSCENIA_SCRIPT_OK) {
                            proscenia_value_t cur_sc{};
                            if (script_host->vtable->invoke_method(
                                    script_host, m_cur, PROSCENIA_VM_HANDLE_NULL, 0u, nullptr,
                                    &cur_sc, &err) == PROSCENIA_SCRIPT_OK &&
                                cur_sc.as.obj != PROSCENIA_VM_HANDLE_NULL) {
                                (void)script_host->vtable->invoke_method(
                                    script_host, m_set_sc, PROSCENIA_VM_HANDLE_NULL, 1u, &cur_sc,
                                    nullptr, &err);
                            }
                        }
                    }
                    boot_step("thread_sleep:find");
                    proscenia_vm_class_t cls_thread = PROSCENIA_VM_HANDLE_NULL;
                    if (asm_mscorlib != PROSCENIA_VM_HANDLE_NULL &&
                        script_host->vtable->find_class(script_host, asm_mscorlib,
                                                        "System.Threading", "Thread",
                                                        &cls_thread) == PROSCENIA_SCRIPT_OK) {
                        (void)script_host->vtable->find_method(script_host, cls_thread, "Sleep", 1u,
                                                               &m_sleep);
                    }

                    // Manifest-driven Unity boot sequence (matches tools/proscenia_player).
                    boot_step("runtime_init:load_json");
                    std::vector<proscenia::RuntimeInitEntry> init_entries;
                    const std::string init_json_path =
                        (fs::path(rcfg.game_data_dir) / "RuntimeInitializeOnLoads.json").string();
                    if (auto ri = proscenia::load_runtime_initialize_on_loads(init_json_path); ri) {
                        init_entries = std::move(ri.value());
                        init_total = init_entries.size();
                        std::unordered_set<std::string> seen_asms;
                        for (const auto& entry : init_entries) {
                            if (!entry.assembly_name.empty() &&
                                seen_asms.insert(entry.assembly_name).second) {
                                boot_step("load_asm:" + entry.assembly_name);
                                (void)load_asm(entry.assembly_name);
                            }
                        }
                    } else {
                        boot_detail = "RuntimeInitializeOnLoads missing: " + ri.error().message;
                    }

                    auto run_phase = [&](proscenia::RuntimeInitLoadType phase) {
                        const int32_t want = static_cast<int32_t>(phase);
                        const char* pname = proscenia::runtime_init_load_type_name(want);
                        size_t phase_invoked = 0;
                        for (const auto& entry : init_entries) {
                            if (entry.load_type != want) continue;
                            boot_step(std::string("init:") + pname + " " + entry.assembly_name +
                                      " " + entry.class_name + "::" + entry.method_name);
                            const std::vector<proscenia::RuntimeInitEntry> single{entry};
                            auto pr = runtime->dispatch_runtime_init_phase(single, phase, true);
                            if (pr) phase_invoked += pr.value();
                        }
                        init_invoked += phase_invoked;
                        __android_log_print(ANDROID_LOG_INFO, kLogTag, "BOOT phase=%s invoked=%zu",
                                            pname, phase_invoked);
                    };
                    run_phase(proscenia::RuntimeInitLoadType::SubsystemRegistration);
                    run_phase(proscenia::RuntimeInitLoadType::AfterAssembliesLoaded);
                    run_phase(proscenia::RuntimeInitLoadType::BeforeSplashScreen);
                    boot_step("scene:level0");
                    scene_gos = obj_bridge->materialize_scene(script_host, "level0");
                    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                                        "BOOT level0 materialized GOs=%zu", scene_gos);
                    run_phase(proscenia::RuntimeInitLoadType::BeforeSceneLoad);
                    boot_step("boot:step_frame");
                    (void)runtime->step_frame(1.0f / 60.0f);
                    boot_step("boot:awaken_1");
                    obj_bridge->awaken_instantiated_behaviours(script_host);
                    run_phase(proscenia::RuntimeInitLoadType::AfterSceneLoad);
                    boot_step("boot:awaken_2");
                    obj_bridge->awaken_instantiated_behaviours(script_host);

                    game_booted = true;
                    vm_status = std::string("LeanCLR (") +
                                (plan.runtime_config.forbid_jit ? "no-JIT" : "JIT-allowed") +
                                ") running";
                    boot_step("loop:entered");
                }
            }
        }
    }
#else
    vm_status = "LeanCLR not compiled into this APK";
#endif

    if (assets && obj_bridge) {
        proscenia::PlayerRendererConfig rcfg{};
        rcfg.max_texture_dim = 8192u;
        rcfg.max_rt_dim = 2048u;
        rcfg.flip_rt_v = true;
        rcfg.bg_cover_close_aspect = true;
        rcfg.log_texture_uploads = false;
        rcfg.log_texture_failures = false;
        proscenia::TextRasterizerOps tops{};
        tops.has_embedded_font = [&](std::string_view nk) -> bool {
            return registered_fonts.contains(std::string(nk));
        };
        tops.rasterize = [&](std::string_view clean_utf8, float px_size, uint32_t max_w,
                             uint32_t max_h, int32_t horiz_align, std::string_view font_name,
                             std::vector<uint8_t>& out_rgba, uint32_t& out_w,
                             uint32_t& out_h) -> bool {
            const std::string fk = proscenia::normalize_font_key(font_name);
            return rasterize_text_android(std::string(clean_utf8), px_size, max_w, max_h,
                                          horiz_align, fk, out_w, out_h, out_rgba);
        };
        tops.rasterize_alpha = [&](std::string_view clean_utf8,
                                   const std::vector<uint8_t>& char_alpha, float px_size,
                                   uint32_t max_w, uint32_t max_h, int32_t horiz_align,
                                   std::string_view font_name, std::vector<uint8_t>& out_rgba,
                                   uint32_t& out_w, uint32_t& out_h) -> bool {
            const std::string fk = proscenia::normalize_font_key(font_name);
            return rasterize_text_android(std::string(clean_utf8), px_size, max_w, max_h,
                                          horiz_align, fk, out_w, out_h, out_rgba, &char_alpha,
                                          nullptr);
        };
        tops.rasterize_rgba = [&](std::string_view clean_utf8,
                                  const std::vector<uint8_t>& char_rgba, float px_size,
                                  uint32_t max_w, uint32_t max_h, int32_t horiz_align,
                                  std::string_view font_name, std::vector<uint8_t>& out_rgba,
                                  uint32_t& out_w, uint32_t& out_h) -> bool {
            const std::string fk = proscenia::normalize_font_key(font_name);
            return rasterize_text_android(std::string(clean_utf8), px_size, max_w, max_h,
                                          horiz_align, fk, out_w, out_h, out_rgba, nullptr,
                                          &char_rgba);
        };
        frame_renderer = std::make_unique<proscenia::PlayerFrameRenderer>(
            *assets, *obj_bridge, rcfg, std::move(tops));
#if defined(PROSCENIA_HAS_GLES)
        obj_bridge->set_camera_render_callback(
            [&](const proscenia::NativeAssetObject& cam,
                proscenia::NativeAssetObject& target_rt) -> bool {
                if (!render_ready || !frame_renderer || !script_host) return false;
                return frame_renderer->render_camera_to_rt(renderer, script_host, cam, target_rt,
                                                           static_cast<int>(frame_idx));
            });
        obj_bridge->set_texture_destroyed_callback(
            [&](const proscenia::NativeAssetObject& obj) {
                if (render_ready && frame_renderer) {
                    frame_renderer->evict_texture(renderer, &obj);
                }
            });
        obj_bridge->set_bundle_unloaded_callback(
            [&](const std::string& file_key, bool unload_all) {
                if (unload_all) {
                    if (render_ready && frame_renderer) {
                        (void)frame_renderer->evict_textures_for_file(renderer, file_key);
                    }
                    if (assets) {
                        (void)assets->unregister_bundle_file(file_key);
                    }
                }
            });
#endif
    }

    auto update_status_snapshot = [&]() {
        std::ostringstream os;
        os << "Proscenia Android (" << plan.probe.unity_version.raw << ")\n";
        if (!plan.game_title.empty()) os << "Title: " << plan.game_title << "\n";
        os << "VM: " << vm_status << "\n";
        os << "Render: " << render_status << " | Game: " << game_w << "x" << game_h
           << " -> Screen: " << cur_w << "x" << cur_h << " | Audio: " << audio_status << "\n";
        os << "Frame: " << frame_idx << " (" << static_cast<int>(fps_est) << "fps) | GOs: "
           << scene_gos << " | Init: " << init_invoked << "/" << init_total << "\n";
        os << "Tex: " << tex_uploaded << "/" << tex_failed << " | Spr: " << spr_quads_last
           << " | Msh: " << mesh_draws_last << " | UI: " << ui_quads_last
           << " | Txt: " << txt_quads_last << " | Cv: " << canvas_count_last
           << " | BgM: " << (frame_renderer ? frame_renderer->bg_material_count() : 0u) << "\n";
        os << "Clicks: " << click_count << " | AudioEv: " << audio_play_events
           << " | Fnt: " << registered_fonts.size() << "\n";
        if (!active_bcl_dir.empty()) {
            os << "BCL: " << active_bcl_dir << "\n";
        }
        if (!last_diag_err.empty()) {
            os << "LastErr: " << last_diag_err << "\n";
        } else if (g_last_lc_err[0] != '\0') {
            os << "LC: " << g_last_lc_err << "\n";
        }
        const std::string logs = format_hud_logs();
        if (!logs.empty()) {
            os << "Logs:\n" << logs << "\n";
        }
        if (!prev_crash_step.empty()) {
            os << "Prev crash step: " << prev_crash_step << "\n";
        }
        if (!boot_detail.empty()) os << boot_detail << "\n";
        if (!plan.warnings.empty()) {
            os << "Warnings:\n";
            for (const auto& w : plan.warnings) os << "  - " << w << "\n";
        }
        if (!game_booted) {
            os << "\n" << proscenia::tyranor::format_launch_summary(plan);
        }
        set_status(os.str());
    };

    update_status_snapshot();

    std::vector<UiHitEntry> ui_hits;
    const proscenia::NativeAssetObject* active_slider_comp = nullptr;
    const proscenia::NativeAssetObject* pressed_primary_comp = nullptr;
    bool pressed_primary_is_slider = false;
    proscenia::Rect active_slider_rect{};
    int32_t active_slider_dir = 0;
    std::vector<const proscenia::NativeAssetObject*> active_pointer_comps;
    std::vector<TouchEvent> deferred_touches;
    const auto loop_t0 = std::chrono::steady_clock::now();
    auto last_t = loop_t0;
    auto last_status_t = loop_t0;
    int async_pump_errs = 0;

    for (;;) {
        bool should_stop = false;
        bool is_paused = false;
        std::vector<TouchEvent> touches;
        ANativeWindow* next_win = nullptr;
        bool do_surface = false;
        bool do_detach = false;
        bool do_resize = false;
        uint32_t new_w = cur_w;
        uint32_t new_h = cur_h;

        {
            std::unique_lock<std::mutex> lock(mu);
            should_stop = stop_requested;
            is_paused = paused;
            if (!should_stop && (surface_dirty || resize_dirty)) {
                do_surface = surface_dirty;
                do_detach = detach_requested;
                next_win = pending_window;
                pending_window = nullptr;
                surface_dirty = false;
                detach_requested = false;
                do_resize = resize_dirty;
                resize_dirty = false;
                new_w = req_width;
                new_h = req_height;
            }
            if (!touch_queue.empty()) {
                touches.swap(touch_queue);
            }
        }

        if (do_surface) {
#if defined(PROSCENIA_HAS_GLES)
            if (render_ready) {
                (void)renderer.attach_native_window(nullptr);
            }
#endif
            if (active_window) {
                ANativeWindow_release(active_window);
                active_window = nullptr;
            }
            if (!do_detach && next_win) {
                active_window = next_win;
                cur_w = new_w > 0u ? new_w : static_cast<uint32_t>(ANativeWindow_getWidth(active_window));
                cur_h = new_h > 0u ? new_h : static_cast<uint32_t>(ANativeWindow_getHeight(active_window));
#if defined(PROSCENIA_HAS_GLES)
                if (render_ready) {
                    renderer.resize(cur_w, cur_h);
                    if (auto r = renderer.attach_native_window(active_window); !r) {
                        render_status = "gles3 attach failed: " + r.error().message;
                        __android_log_print(ANDROID_LOG_WARN, kLogTag, "%s",
                                            render_status.c_str());
                        ANativeWindow_release(active_window);
                        active_window = nullptr;
                    } else {
                        render_status = "gles3 presenting";
                    }
                }
#endif
            } else {
                if (next_win) ANativeWindow_release(next_win);
                std::lock_guard<std::mutex> lock(mu);
                detach_ack = true;
                cv_detached.notify_all();
            }
        }
        if (do_resize && new_w > 0u && new_h > 0u) {
            cur_w = new_w;
            cur_h = new_h;
#if defined(PROSCENIA_HAS_GLES)
            if (render_ready) renderer.resize(cur_w, cur_h);
#endif
        }
        if (should_stop) break;

        if (is_paused && !active_window) {
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, std::chrono::milliseconds(50));
            continue;
        }

        const auto now = std::chrono::steady_clock::now();
        const float raw_dt = std::chrono::duration<float>(now - last_t).count();
        const float dt = std::clamp(raw_dt, 1.0f / 240.0f, 1.0f / 15.0f);
        if (raw_dt > 1e-4f) {
            const float inst_fps = 1.0f / raw_dt;
            fps_est = fps_est <= 0.1f ? inst_fps : (fps_est * 0.85f + inst_fps * 0.15f);
        }
        last_t = now;

        // Apply any logical resolution requested by Screen.SetResolution and recompute
        // centered aspect-fit presentation rect inside the physical display surface.
        {
            const int32_t pw = pending_game_w.exchange(0, std::memory_order_relaxed);
            const int32_t ph = pending_game_h.exchange(0, std::memory_order_relaxed);
            if (pw >= 160 && ph >= 160) {
                game_w = static_cast<uint32_t>(pw);
                game_h = static_cast<uint32_t>(ph);
                if (obj_bridge) {
                    obj_bridge->set_screen_size(pw, ph);
                }
            }
            const float sw = static_cast<float>(std::max<uint32_t>(1u, cur_w));
            const float sh = static_cast<float>(std::max<uint32_t>(1u, cur_h));
            const float src_a = static_cast<float>(std::max<uint32_t>(1u, game_w)) /
                                static_cast<float>(std::max<uint32_t>(1u, game_h));
            const float dst_a = sw / sh;
            if (src_a > dst_a) {
                present_rect.width = sw;
                present_rect.height = sw / src_a;
                present_rect.x = 0.0f;
                present_rect.y = (sh - present_rect.height) * 0.5f;
            } else {
                present_rect.height = sh;
                present_rect.width = sh * src_a;
                present_rect.x = (sw - present_rect.width) * 0.5f;
                present_rect.y = 0.0f;
            }
        }

        if (game_booted && obj_bridge && script_host && runtime) {
            // Map physical touch coordinates through present_rect into game_w x game_h space.
            // Defer release events that arrive in the same frame as a press so Unity Update()
            // loops always observe at least one full frame of pressed state.
            if (!deferred_touches.empty()) {
                deferred_touches.insert(deferred_touches.end(), touches.begin(), touches.end());
                touches.swap(deferred_touches);
                deferred_touches.clear();
            }
            const float inv_sx = static_cast<float>(std::max<uint32_t>(1u, game_w)) /
                                 std::max(1.0f, present_rect.width);
            const float inv_sy = static_cast<float>(std::max<uint32_t>(1u, game_h)) /
                                 std::max(1.0f, present_rect.height);
            bool saw_down_this_frame = false;
            for (size_t ti = 0; ti < touches.size(); ++ti) {
                const auto& ev = touches[ti];
                if (ev.action == 1 && saw_down_this_frame) {
                    deferred_touches.assign(touches.begin() + static_cast<std::ptrdiff_t>(ti),
                                            touches.end());
                    break;
                }
                const float gx = (ev.x - present_rect.x) * inv_sx;
                const float gy = (ev.y - present_rect.y) * inv_sy;
                const bool inside =
                    (ev.x >= present_rect.x && ev.x <= present_rect.x + present_rect.width &&
                     ev.y >= present_rect.y && ev.y <= present_rect.y + present_rect.height);
                const float py_unity = static_cast<float>(game_h) - gy;
                obj_bridge->set_pointer_pos(gx, py_unity);
                if (ev.action == 0 && inside) {
                    saw_down_this_frame = true;
                    active_slider_comp = nullptr;
                    pressed_primary_comp = nullptr;
                    pressed_primary_is_slider = false;
                    active_pointer_comps.clear();
                    obj_bridge->set_mouse_button(0, true);
                    const auto hit = resolve_ui_click_target(ui_hits, gx, gy);
                    if (hit.blocked || !hit.hit) {
                        obj_bridge->clear_event_system_selection(script_host);
                    } else {
                        char cbuf[256] = {};
                        proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
                        if (hit.primary_comp) {
                            if (!obj_bridge->is_selectable_interactable(script_host,
                                                                          hit.primary_comp)) {
                                obj_bridge->clear_event_system_selection(script_host);
                            } else {
                                (void)obj_bridge->invoke_pointer_handler(
                                    script_host, hit.primary_comp, &cerr, 0x02u);
                                pressed_primary_comp = hit.primary_comp;
                                pressed_primary_is_slider = hit.primary_slider;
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
                                            active_slider_rect, active_slider_dir, gx, gy);
                                        cbuf[0] = '\0';
                                        if (obj_bridge->invoke_slider_set(
                                                script_host, hit.primary_comp, vnorm, &cerr)) {
                                            ++click_count;
                                        }
                                    }
                                }
                                for (const auto* sib : hit.pointer_comps) {
                                    if (sib == hit.primary_comp) continue;
                                    cbuf[0] = '\0';
                                    (void)obj_bridge->invoke_pointer_handler(script_host, sib,
                                                                             &cerr, 0x02u);
                                    active_pointer_comps.push_back(sib);
                                }
                            }
                        } else {
                            for (const auto* sib : hit.pointer_comps) {
                                cbuf[0] = '\0';
                                const bool ok = obj_bridge->invoke_pointer_handler(
                                    script_host, sib, &cerr, 0x02u);
                                active_pointer_comps.push_back(sib);
                                if (ok) ++click_count;
                            }
                        }
                    }
                } else if (ev.action == 2 && active_slider_comp &&
                           ((active_slider_dir == 2 || active_slider_dir == 3)
                                ? (active_slider_rect.height > 1.0f)
                                : (active_slider_rect.width > 1.0f))) {
                    bool still_live = false;
                    for (const auto& h : ui_hits) {
                        if (h.comp == active_slider_comp) {
                            still_live = true;
                            break;
                        }
                    }
                    if (still_live) {
                        char cbuf[256] = {};
                        proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
                        const float vnorm =
                            compute_slider_norm(active_slider_rect, active_slider_dir, gx, gy);
                        (void)obj_bridge->invoke_slider_set(script_host, active_slider_comp, vnorm,
                                                            &cerr);
                    } else {
                        active_slider_comp = nullptr;
                    }
                } else if (ev.action == 1) {
                    active_slider_comp = nullptr;
                    obj_bridge->set_mouse_button(0, false);
                    const auto up_hit = resolve_ui_click_target(ui_hits, gx, gy);
                    if (pressed_primary_comp) {
                        const proscenia::NativeAssetObject* target = pressed_primary_comp;
                        const bool was_slider = pressed_primary_is_slider;
                        pressed_primary_comp = nullptr;
                        pressed_primary_is_slider = false;
                        if (obj_bridge->is_object_alive(target)) {
                            char cbuf[256] = {};
                            proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
                            (void)obj_bridge->invoke_pointer_handler(script_host, target, &cerr,
                                                                     0x04u);
                            if (!was_slider && up_hit.hit && !up_hit.blocked &&
                                up_hit.primary_comp == target &&
                                obj_bridge->is_object_alive(target) &&
                                obj_bridge->is_selectable_interactable(script_host, target)) {
                                cbuf[0] = '\0';
                                if (obj_bridge->invoke_button_click(script_host, target, &cerr)) {
                                    ++click_count;
                                }
                            }
                        }
                    }
                    for (const auto* pc : active_pointer_comps) {
                        if (!obj_bridge->is_object_alive(pc)) continue;
                        const bool in_up_hit =
                            up_hit.hit && !up_hit.blocked &&
                            (std::find(up_hit.pointer_comps.begin(), up_hit.pointer_comps.end(),
                                       pc) != up_hit.pointer_comps.end());
                        const uint32_t mask = in_up_hit ? 0x0Cu : 0x04u;
                        char cbuf[256] = {};
                        proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
                        (void)obj_bridge->invoke_pointer_handler(script_host, pc, &cerr, mask);
                    }
                    active_pointer_comps.clear();
                }
            }

            if (m_sleep != PROSCENIA_VM_HANDLE_NULL && (frame_idx < 30 || (frame_idx & 15) == 0)) {
                char ebuf[128] = {};
                proscenia_error_buf_t e{ebuf, sizeof(ebuf)};
                proscenia_value_t ms{};
                ms.kind = PROSCENIA_VAL_I32;
                ms.as.i32 = (frame_idx < 10) ? 5 : 2;
                (void)script_host->vtable->invoke_method(script_host, m_sleep,
                                                         PROSCENIA_VM_HANDLE_NULL, 1u, &ms, nullptr,
                                                         &e);
            }

            obj_bridge->clear_event_system_selection(script_host, true);
            obj_bridge->pump_native_input(script_host);
            (void)runtime->step_frame(dt);
            obj_bridge->pump_async_operations(script_host);
            obj_bridge->awaken_instantiated_behaviours(script_host);
            obj_bridge->tick_behaviour_update(script_host);
            obj_bridge->tick_coroutines(script_host, dt);
            obj_bridge->tick_video_players(script_host, dt);

            auto pump_void = [&](proscenia_vm_method_t m, const char* tag) {
                if (m == PROSCENIA_VM_HANDLE_NULL) return;
                char ebuf[256] = {};
                proscenia_error_buf_t e{ebuf, sizeof(ebuf)};
                if (script_host->vtable->invoke_method(script_host, m, PROSCENIA_VM_HANDLE_NULL, 0u,
                                                       nullptr, nullptr, &e) !=
                        PROSCENIA_SCRIPT_OK &&
                    async_pump_errs++ < 8) {
                    last_diag_err = std::string(tag) + ": " + ebuf;
                    __android_log_print(ANDROID_LOG_WARN, kLogTag, "%s err=%s", tag, ebuf);
                }
            };
            pump_void(m_aw_upd, "AW_UPD");
            pump_void(m_aw_eof, "AW_EOF");
            pump_void(m_sync_exec, "SYNC");
            obj_bridge->end_input_frame();

#if defined(PROSCENIA_HAS_GLES)
            if (render_ready && frame_renderer) {
                frame_renderer->upload_queued_textures(renderer, static_cast<int>(frame_idx));
                tex_uploaded = frame_renderer->tex_uploaded_count();
            }
#endif

#if defined(PROSCENIA_HAS_AAUDIO)
            if (audio_ready) {
                audio.update(dt);
                for (auto it = active_streams.begin(); it != active_streams.end();) {
                    auto& st = it->second;
                    bool eof_done = false;
#if defined(PROSCENIA_HAS_STB_VORBIS)
                    if (st.vorbis) {
                        const uint32_t ch = st.channels > 0u ? st.channels : 2u;
                        stream_scratch.resize(static_cast<size_t>(4096u) * ch);
                        for (int k = 0; k < 4; ++k) {
                            if (audio.stream_free_frames(st.voice_id) < 4096u) break;
                            int got = stb_vorbis_get_samples_float_interleaved(
                                st.vorbis, static_cast<int>(ch), stream_scratch.data(),
                                static_cast<int>(stream_scratch.size()));
                            if (got <= 0 && st.loop) {
                                stb_vorbis_seek_start(st.vorbis);
                                got = stb_vorbis_get_samples_float_interleaved(
                                    st.vorbis, static_cast<int>(ch), stream_scratch.data(),
                                    static_cast<int>(stream_scratch.size()));
                            }
                            if (got <= 0) {
                                if (!st.loop) eof_done = true;
                                break;
                            }
                            audio.push_pcm_stream_f32(
                                st.voice_id,
                                std::span<const float>(stream_scratch.data(),
                                                       static_cast<size_t>(got) * ch));
                        }
                        if (eof_done) {
                            close_active_stream(st);
                            it = active_streams.erase(it);
                            continue;
                        }
                        ++it;
                        continue;
                    }
#endif
                    if (st.clip) {
                        for (int k = 0; k < 2; ++k) {
                            if (audio.stream_free_frames(st.voice_id) < 4096u) break;
                            if (!obj_bridge->invoke_audio_pcm_reader(script_host, *st.clip, 4096u,
                                                                     stream_scratch)) {
                                break;
                            }
                            if (stream_scratch.empty()) break;
                            audio.push_pcm_stream_f32(st.voice_id, stream_scratch);
                        }
                    }
                    ++it;
                }
            }
#endif
        } else {
#if defined(PROSCENIA_HAS_AAUDIO)
            if (audio_ready) audio.update(dt);
#endif
        }

#if defined(PROSCENIA_HAS_GLES)
        if (render_ready && active_window) {
            proscenia::FrameClearParams clear{};
            clear.color = proscenia::Color{0.0f, 0.0f, 0.0f, 1.0f};
            renderer.begin_frame(clear);

            const float vw = static_cast<float>(std::max<uint32_t>(1u, game_w));
            const float vh = static_cast<float>(std::max<uint32_t>(1u, game_h));

            if (game_rt == proscenia::kNullTextureHandle || game_rt_w != game_w ||
                game_rt_h != game_h) {
                if (game_rt != proscenia::kNullTextureHandle) {
                    renderer.destroy_texture(game_rt);
                    game_rt = proscenia::kNullTextureHandle;
                }
                if (auto rtr = renderer.create_render_target(game_w, game_h, false); rtr) {
                    game_rt = rtr.value();
                    game_rt_w = game_w;
                    game_rt_h = game_h;
                }
            }

            bool drew_any = false;
            bool in_game_rt = false;
            if (game_booted && frame_renderer && script_host) {
                const auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                          now - loop_t0)
                                          .count();
                const auto fstats = frame_renderer->render_frame(
                    renderer, script_host, vw, vh, game_w, game_h, static_cast<int>(frame_idx), total_ms, ui_hits,
                    proscenia::PlayerFrameDiag{}, [&]() {
                        if (game_rt != proscenia::kNullTextureHandle) {
                            in_game_rt = renderer.begin_render_target(
                                game_rt, true, proscenia::Color{0.0f, 0.0f, 0.0f, 1.0f});
                        }
                    });
                tex_uploaded = frame_renderer->tex_uploaded_count();
                spr_quads_last = fstats.sprite_draws;
                mesh_draws_last = fstats.mesh_draws;
                ui_quads_last = fstats.ui_quads;
                txt_quads_last = fstats.ui_texts;
                canvas_count_last = fstats.canvases;
                drew_any = (fstats.ui_quads > 0 || fstats.mesh_draws > 0 ||
                            fstats.sprite_draws > 0 ||
                            !frame_renderer->active_bg_key().empty() ||
                            frame_renderer->bg_material_count() > 0);
            }

            if (!drew_any && splash_tex != proscenia::kNullTextureHandle) {
                if (!in_game_rt && game_rt != proscenia::kNullTextureHandle) {
                    in_game_rt = renderer.begin_render_target(
                        game_rt, true, proscenia::Color{0.06f, 0.08f, 0.13f, 1.0f});
                }
                const float side = std::min(vw, vh) * 0.25f;
                renderer.draw_quad(proscenia::QuadDrawCmd{
                    splash_tex,
                    proscenia::Rect{(vw - side) * 0.5f, (vh - side) * 0.5f, side, side},
                    proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f},
                    proscenia::Color{1.0f, 1.0f, 1.0f, 0.9f}});
            }
            if (in_game_rt) {
                renderer.end_render_target();
                // Flip V because GL FBO row 0 is at the bottom while draw_quad coordinates are top-down.
                renderer.draw_quad(proscenia::QuadDrawCmd{
                    game_rt, present_rect, proscenia::Rect{0.0f, 1.0f, 1.0f, -1.0f},
                    proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f}});
            }
            renderer.end_frame();
        }
#endif

        ++frame_idx;
        if (frame_idx == 1) {
            write_breadcrumb("loop:frame1_ok");
        } else if (frame_idx == 3) {
            write_breadcrumb("OK:frame=3");
        }
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_status_t).count() >=
            250) {
            update_status_snapshot();
            last_status_t = now;
        }

        // Pace loop gently around ~60 Hz when not sleeping inside managed code.
        const auto elapsed = std::chrono::steady_clock::now() - now;
        constexpr auto kTarget = std::chrono::milliseconds(16);
        if (elapsed < kTarget) {
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, kTarget - elapsed, [this] { return stop_requested || surface_dirty; });
        }
    }

    // Clean shutdown strictly on owning thread.
    if (obj_bridge) {
        obj_bridge->set_camera_render_callback(nullptr);
        obj_bridge->set_texture_destroyed_callback(nullptr);
        obj_bridge->set_bundle_unloaded_callback(nullptr);
    }
    if (game_booted && obj_bridge && script_host) {
        obj_bridge->invoke_application_quit(script_host);
    }
#if defined(PROSCENIA_HAS_GLES)
    if (render_ready) {
        if (frame_renderer) {
            frame_renderer->destroy_gpu_resources(renderer);
        }
        if (game_rt != proscenia::kNullTextureHandle) {
            renderer.destroy_texture(game_rt);
            game_rt = proscenia::kNullTextureHandle;
        }
        if (splash_tex != proscenia::kNullTextureHandle) {
            renderer.destroy_texture(splash_tex);
            splash_tex = proscenia::kNullTextureHandle;
        }
        (void)renderer.attach_native_window(nullptr);
        renderer.shutdown();
    }
#endif
    if (active_window) {
        ANativeWindow_release(active_window);
        active_window = nullptr;
    }
#if defined(PROSCENIA_HAS_AAUDIO)
    for (auto& [k, st] : active_streams) {
        (void)k;
        close_active_stream(st);
    }
    active_streams.clear();
    if (obj_bridge) {
        obj_bridge->set_audio_backend(nullptr);
    }
    if (audio_ready) {
        audio.shutdown();
    }
#endif
    if (obj_bridge && script_host) {
        obj_bridge->release_all(script_host);
    }
    obj_bridge.reset();
    if (runtime) {
        runtime->shutdown();
        runtime.reset();
    }
    if (script_host && script_host->vtable && script_host->vtable->destroy) {
        script_host->vtable->destroy(script_host);
        script_host = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(mu);
        detach_ack = true;
        cv_detached.notify_all();
    }
}

} // namespace

extern "C" {

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* /*reserved*/) {
    g_jvm = vm;
    JNIEnv* env = nullptr;
    if (vm && vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK && env) {
        jclass local_cls = env->FindClass("com/tyranor/runtime/proscenia/LaunchActivity");
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        } else if (local_cls) {
            g_activity_cls = static_cast<jclass>(env->NewGlobalRef(local_cls));
            g_register_font_mid = env->GetStaticMethodID(
                g_activity_cls, "registerEmbeddedFont", "(Ljava/lang/String;[BLjava/lang/String;)Z");
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                g_register_font_mid = nullptr;
            }
            g_raster_text_mid = env->GetStaticMethodID(
                g_activity_cls, "rasterizeTextRgba",
                "(Ljava/lang/String;FIIILjava/lang/String;[I)[B");
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                g_raster_text_mid = nullptr;
            }
            g_raster_text_styled_mid = env->GetStaticMethodID(
                g_activity_cls, "rasterizeTextRgbaStyled",
                "(Ljava/lang/String;FIIILjava/lang/String;[B[B[I)[B");
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                g_raster_text_styled_mid = nullptr;
            }
            env->DeleteLocalRef(local_cls);
        }
    }
    return JNI_VERSION_1_6;
}

JNIEXPORT jlong JNICALL
Java_com_tyranor_runtime_proscenia_LaunchActivity_nativeCreatePlatformHost(
    JNIEnv* env, jclass /*clazz*/, jstring folder_path, jstring game_title, jint protocol_version,
    jstring settings_json, jstring files_dir, jstring cache_dir, jint width, jint height) {
    auto* host = new NativePlatformHost();
    host->intent.folder_path = jstring_to_std_string(env, folder_path);
    host->intent.game_title = jstring_to_std_string(env, game_title);
    host->intent.protocol_version = static_cast<int32_t>(protocol_version);
    host->intent.settings_json = jstring_to_std_string(env, settings_json);
    host->files_dir = jstring_to_std_string(env, files_dir);
    host->cache_dir = jstring_to_std_string(env, cache_dir);
    host->init_width = static_cast<uint32_t>(width > 0 ? width : 1280);
    host->init_height = static_cast<uint32_t>(height > 0 ? height : 720);
    host->req_width = host->init_width;
    host->req_height = host->init_height;
    host->start();
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(host));
}

JNIEXPORT jstring JNICALL
Java_com_tyranor_runtime_proscenia_LaunchActivity_nativeGetPlatformStatus(
    JNIEnv* env, jclass /*clazz*/, jlong handle) {
    if (handle == 0) {
        return env->NewStringUTF("Platform host unavailable");
    }
    auto* host = reinterpret_cast<NativePlatformHost*>(static_cast<uintptr_t>(handle));
    return env->NewStringUTF(host->get_status().c_str());
}

JNIEXPORT void JNICALL
Java_com_tyranor_runtime_proscenia_LaunchActivity_nativeAttachSurface(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jobject surface, jint width, jint height) {
    if (handle == 0 || !env || !surface) return;
    auto* host = reinterpret_cast<NativePlatformHost*>(static_cast<uintptr_t>(handle));
    ANativeWindow* win = ANativeWindow_fromSurface(env, surface);
    if (!win) return;
    host->attach_surface(win, static_cast<uint32_t>(width > 0 ? width : ANativeWindow_getWidth(win)),
                         static_cast<uint32_t>(height > 0 ? height : ANativeWindow_getHeight(win)));
}

JNIEXPORT void JNICALL
Java_com_tyranor_runtime_proscenia_LaunchActivity_nativeResizeSurface(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong handle, jint width, jint height) {
    if (handle == 0 || width <= 0 || height <= 0) return;
    auto* host = reinterpret_cast<NativePlatformHost*>(static_cast<uintptr_t>(handle));
    host->resize_surface(static_cast<uint32_t>(width), static_cast<uint32_t>(height));
}

JNIEXPORT void JNICALL
Java_com_tyranor_runtime_proscenia_LaunchActivity_nativeDetachSurface(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong handle) {
    if (handle == 0) return;
    auto* host = reinterpret_cast<NativePlatformHost*>(static_cast<uintptr_t>(handle));
    host->detach_surface();
}

JNIEXPORT void JNICALL
Java_com_tyranor_runtime_proscenia_LaunchActivity_nativeSetPaused(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong handle, jboolean paused) {
    if (handle == 0) return;
    auto* host = reinterpret_cast<NativePlatformHost*>(static_cast<uintptr_t>(handle));
    host->set_paused(paused == JNI_TRUE);
}

JNIEXPORT void JNICALL
Java_com_tyranor_runtime_proscenia_LaunchActivity_nativeTouchEvent(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong handle, jint action, jfloat x, jfloat y) {
    if (handle == 0) return;
    auto* host = reinterpret_cast<NativePlatformHost*>(static_cast<uintptr_t>(handle));
    host->push_touch(static_cast<int32_t>(action), static_cast<float>(x), static_cast<float>(y));
}

JNIEXPORT void JNICALL
Java_com_tyranor_runtime_proscenia_LaunchActivity_nativeDestroyPlatformHost(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong handle) {
    if (handle == 0) return;
    auto* host = reinterpret_cast<NativePlatformHost*>(static_cast<uintptr_t>(handle));
    delete host;
}

JNIEXPORT jlong JNICALL
Java_com_tyranor_runtime_proscenia_LaunchActivity_nativeCreatePlaytimeTracker(
    JNIEnv* /*env*/, jclass /*clazz*/) {
    auto* tracker = new proscenia::tyranor::TyranorPlaytimeTracker();
    return static_cast<jlong>(reinterpret_cast<uintptr_t>(tracker));
}

JNIEXPORT jboolean JNICALL
Java_com_tyranor_runtime_proscenia_LaunchActivity_nativeStartPlaytimeSession(
    JNIEnv* env, jclass /*clazz*/, jlong handle, jstring folder_path, jstring package_name,
    jlong wall_started_at_millis) {
    if (handle == 0) return JNI_FALSE;
    auto* tracker =
        reinterpret_cast<proscenia::tyranor::TyranorPlaytimeTracker*>(static_cast<uintptr_t>(handle));
    auto res = tracker->start_session(jstring_to_std_string(env, folder_path),
                                      jstring_to_std_string(env, package_name),
                                      static_cast<int64_t>(wall_started_at_millis));
    if (!res) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag, "start_session failed: %s",
                            res.error().message.c_str());
        return JNI_FALSE;
    }
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_tyranor_runtime_proscenia_LaunchActivity_nativeFlushPlaytime(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong handle, jlong delta_millis, jint local_year,
    jint local_month, jint local_day, jlong wall_ended_at_millis) {
    if (handle == 0) return JNI_FALSE;
    auto* tracker =
        reinterpret_cast<proscenia::tyranor::TyranorPlaytimeTracker*>(static_cast<uintptr_t>(handle));
    const int64_t epoch_day = proscenia::tyranor::days_from_civil(
        static_cast<int64_t>(local_year), static_cast<uint32_t>(local_month),
        static_cast<uint32_t>(local_day));
    tracker->add_active_duration(static_cast<int64_t>(delta_millis), epoch_day,
                                 static_cast<int64_t>(wall_ended_at_millis));
    auto res = tracker->publish();
    if (!res) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag, "playtime publish failed: %s",
                            res.error().message.c_str());
        return JNI_FALSE;
    }
    return res.value() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_tyranor_runtime_proscenia_LaunchActivity_nativeDestroyPlaytimeTracker(
    JNIEnv* /*env*/, jclass /*clazz*/, jlong handle) {
    if (handle == 0) return;
    auto* tracker =
        reinterpret_cast<proscenia::tyranor::TyranorPlaytimeTracker*>(static_cast<uintptr_t>(handle));
    delete tracker;
}

} // extern "C"
