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
#include "proscenia/engine/runtime.hpp"
#include "proscenia/engine/ui_layout.hpp"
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

JavaVM* g_jvm = nullptr;
jclass g_activity_cls = nullptr;
jmethodID g_decode_mid = nullptr;
jmethodID g_register_font_mid = nullptr;
jmethodID g_raster_text_mid = nullptr;

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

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

struct UiTextAlign {
    int32_t horiz = 1; // 0=left, 1=center, 2=right
    int32_t vert = 1;  // 0=top, 1=middle, 2=bottom
};

UiTextAlign map_text_alignment_full(int32_t unity_align, bool is_tmp) noexcept {
    UiTextAlign out{};
    if (unity_align < 0) return out;
    if (is_tmp) {
        const int32_t h = unity_align & 0xFF;
        if (h == 1) out.horiz = 0;
        else if (h == 4) out.horiz = 2;
        else out.horiz = 1;
        const int32_t v = unity_align & 0xFF00;
        if (v & 0x0100) out.vert = 0;
        else if (v & 0x0400) out.vert = 2;
        else out.vert = 1;
        return out;
    }
    out.horiz = std::clamp(unity_align % 3, 0, 2);
    out.vert = std::clamp(unity_align / 3, 0, 2);
    return out;
}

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
                            uint32_t& out_h, std::vector<uint8_t>& out_rgba) {
    if (text.empty() || max_w == 0u || max_h == 0u || !g_jvm || !g_activity_cls ||
        !g_raster_text_mid) {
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
    if (jtext && jdims) {
        auto* jrgba = static_cast<jbyteArray>(env->CallStaticObjectMethod(
            g_activity_cls, g_raster_text_mid, jtext, static_cast<jfloat>(px_size),
            static_cast<jint>(max_w), static_cast<jint>(max_h), static_cast<jint>(horiz_align),
            jfont, jdims));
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
    if (jdims) env->DeleteLocalRef(jdims);
    if (jfont) env->DeleteLocalRef(jfont);
    if (jtext) env->DeleteLocalRef(jtext);
    if (attached) g_jvm->DetachCurrentThread();
    return ok;
}

int decode_image_android(const uint8_t* raw_data, size_t raw_len, uint8_t* out_buf,
                         int32_t out_len, int32_t stride, int32_t* out_w, int32_t* out_h) {
    if (!raw_data || raw_len == 0u || !g_jvm || !g_activity_cls || !g_decode_mid) {
        return 0;
    }
    JNIEnv* env = nullptr;
    bool attached = false;
    const jint get_rc = g_jvm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (get_rc == JNI_EDETACHED) {
        if (g_jvm->AttachCurrentThread(&env, nullptr) != JNI_OK || !env) {
            return 0;
        }
        attached = true;
    } else if (get_rc != JNI_OK || !env) {
        return 0;
    }
    int ok = 0;
    jbyteArray in_arr = env->NewByteArray(static_cast<jsize>(raw_len));
    jintArray dims_arr = env->NewIntArray(2);
    if (in_arr && dims_arr) {
        env->SetByteArrayRegion(in_arr, 0, static_cast<jsize>(raw_len),
                                reinterpret_cast<const jbyte*>(raw_data));
        const jboolean want_pixels = (out_buf != nullptr) ? JNI_TRUE : JNI_FALSE;
        auto* out_arr = static_cast<jbyteArray>(
            env->CallStaticObjectMethod(g_activity_cls, g_decode_mid, in_arr, dims_arr,
                                        want_pixels));
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        } else if (out_arr) {
            jint dims[2] = {0, 0};
            env->GetIntArrayRegion(dims_arr, 0, 2, dims);
            if (dims[0] > 0 && dims[1] > 0) {
                if (out_w) *out_w = static_cast<int32_t>(dims[0]);
                if (out_h) *out_h = static_cast<int32_t>(dims[1]);
                if (!out_buf) {
                    ok = 1;
                } else {
                    const int64_t w = dims[0];
                    const int64_t h = dims[1];
                    const int64_t row_bytes = w * 4;
                    const int64_t abs_stride =
                        stride >= 0 ? static_cast<int64_t>(stride) : -static_cast<int64_t>(stride);
                    const jsize got_len = env->GetArrayLength(out_arr);
                    if (abs_stride >= row_bytes && out_len > 0 &&
                        static_cast<int64_t>(got_len) >= row_bytes * h) {
                        std::vector<uint8_t> tmp(static_cast<size_t>(row_bytes * h));
                        env->GetByteArrayRegion(out_arr, 0, static_cast<jsize>(tmp.size()),
                                                reinterpret_cast<jbyte*>(tmp.data()));
                        for (int64_t y = 0; y < h; ++y) {
                            uint8_t* dst = out_buf + y * static_cast<int64_t>(stride);
                            std::memcpy(dst, tmp.data() + static_cast<size_t>(y * row_bytes),
                                        static_cast<size_t>(row_bytes));
                        }
                        ok = 1;
                    }
                }
            }
        }
        if (out_arr) env->DeleteLocalRef(out_arr);
    }
    if (dims_arr) env->DeleteLocalRef(dims_arr);
    if (in_arr) env->DeleteLocalRef(in_arr);
    if (attached) g_jvm->DetachCurrentThread();
    return ok;
}

float quat_to_screen_rotation_rad(const proscenia::Quat& q) noexcept {
    // Negated Z rotation matches top-down screen Y convention in tools/proscenia_player.
    const float siny = 2.0f * (q.w * q.z + q.x * q.y);
    const float cosy = 1.0f - 2.0f * (q.y * q.y + q.z * q.z);
    return -std::atan2(siny, cosy);
}

proscenia::Rect intersect_rect(const proscenia::Rect& a, const proscenia::Rect& b) noexcept {
    const float x0 = std::max(a.x, b.x);
    const float y0 = std::max(a.y, b.y);
    const float x1 = std::min(a.x + a.width, b.x + b.width);
    const float y1 = std::min(a.y + a.height, b.y + b.height);
    return proscenia::Rect{x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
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

struct BoundTexRequest {
    std::string file_key;
    int64_t path_id = 0;
    int32_t name_id = 0;
    const proscenia::NativeAssetObject* mat_ptr = nullptr;
    const proscenia::NativeAssetObject* tex_ptr = nullptr;
};

struct GpuTextureEntry {
    proscenia::TextureHandle handle = proscenia::kNullTextureHandle;
    uint32_t width = 0;
    uint32_t height = 0;
    int64_t last_frame = 0;
};

struct UiHitEntry {
    const proscenia::NativeAssetObject* comp = nullptr;
    bool is_pointer_only = false;
    bool is_slider = false;
    int32_t slider_dir = 0; // UnityEngine.UI.Slider.Direction: 0=L->R, 1=R->L, 2=B->T, 3=T->B.
    proscenia::Rect rect;
    proscenia::Rect value_rect;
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

bool is_hierarchy_active(const proscenia::NativeAssetObject* go) noexcept {
    int depth = 0;
    while (go && depth < 64) {
        if (!go->active_self) return false;
        const auto* tr = go->transform;
        go = (tr && tr->parent && tr->parent->owner_go) ? tr->parent->owner_go : nullptr;
        ++depth;
    }
    return true;
}

const proscenia::NativeAssetObject* find_canvas_renderer(
    const proscenia::NativeAssetObject* go) noexcept {
    if (!go) return nullptr;
    for (const auto* c : go->components) {
        if (c && c->class_id == 222) return c;
    }
    return nullptr;
}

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

    std::vector<BoundTexRequest> tex_queue;
    std::unordered_map<std::string, GpuTextureEntry> gpu_textures;
    std::unordered_map<std::string, GpuTextureEntry> text_textures;
    std::vector<proscenia::TextureHandle> mask_rt_pool;
    std::vector<std::pair<uint32_t, uint32_t>> mask_rt_sizes;
    struct OffscreenRtEntry {
        proscenia::TextureHandle handle = proscenia::kNullTextureHandle;
        uint32_t width = 0;
        uint32_t height = 0;
        int64_t last_frame = 0;
    };
    std::unordered_map<const proscenia::NativeAssetObject*, OffscreenRtEntry> offscreen_rts;
    uint32_t game_w = static_cast<uint32_t>(std::clamp(plan.settings.width, 160, 4096));
    uint32_t game_h = static_cast<uint32_t>(std::clamp(plan.settings.height, 160, 4096));
    std::atomic<int32_t> pending_game_w{0};
    std::atomic<int32_t> pending_game_h{0};
    proscenia::TextureHandle game_rt = proscenia::kNullTextureHandle;
    uint32_t game_rt_w = 0;
    uint32_t game_rt_h = 0;
    proscenia::Rect present_rect{0.0f, 0.0f, static_cast<float>(std::max<uint32_t>(1u, cur_w)),
                                 static_cast<float>(std::max<uint32_t>(1u, cur_h))};
    struct CubismMethodCache {
        proscenia_vm_method_t get_mesh = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_main_tex = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_opacity = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_color = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_mult_color = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_screen_color = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_sorting_order = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_blend_add = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_blend_mult = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_is_inverted = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_masks = PROSCENIA_VM_HANDLE_NULL;
    };
    struct CubismDrawStaticCache {
        std::optional<int32_t> blend;
        bool invert_mask = false;
        std::vector<const proscenia::NativeAssetObject*> mask_gos;
    };
    std::unordered_map<proscenia_vm_class_t, CubismMethodCache> cubism_mcache;
    std::unordered_map<const proscenia::NativeAssetObject*, CubismDrawStaticCache> cubism_dcache;
    std::unordered_map<const proscenia::NativeAssetObject*, int64_t> cubism_miss_until;
    std::unordered_set<std::string> registered_fonts;
    std::unordered_set<std::string> failed_textures;
    std::vector<const proscenia::NativeAssetObject*> bg_materials;
    std::string active_bg_key;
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
                if (auto hit = vorbis_setup_cache.find(sample.vorbis_crc32);
                    hit != vorbis_setup_cache.end()) {
                    if (auto ogg_r = proscenia::rebuild_fsb5_vorbis_to_ogg(sample, payload,
                                                                           hit->second);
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
            std::string s = "Booting LeanCLR (no-JIT)...\n" + plan.probe.summary;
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
            rcfg.forbid_jit = true; // Hard no-JIT invariant.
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
                    proscenia_leanclr_set_image_decoder(&decode_image_android);
                    obj_bridge->set_image_decode_callback(
                        [](const uint8_t* raw_data, size_t raw_len, uint32_t& out_w,
                           uint32_t& out_h, std::vector<uint8_t>& out_rgba) -> bool {
                            int32_t w = 0, h = 0;
                            if (!decode_image_android(raw_data, raw_len, nullptr, 0, 0, &w, &h) ||
                                w <= 0 || h <= 0) {
                                return false;
                            }
                            out_rgba.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
                            const int32_t stride = w * 4;
                            if (!decode_image_android(raw_data, raw_len, out_rgba.data(),
                                                      static_cast<int32_t>(out_rgba.size()), stride,
                                                      &w, &h)) {
                                out_rgba.clear();
                                return false;
                            }
                            out_w = static_cast<uint32_t>(w);
                            out_h = static_cast<uint32_t>(h);
                            return true;
                        });
                    obj_bridge->set_texture_bound_callback(
                        [&](const proscenia::NativeAssetObject& mat, int32_t name_id,
                            const proscenia::NativeAssetObject& tex) {
                            tex_queue.push_back(BoundTexRequest{
                                tex.file_key, tex.path_id, name_id,
                                (mat.instance_id != 0) ? &mat : nullptr,
                                (tex.instance_id != 0) ? &tex : nullptr});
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
                                        if (!one_shot && src.instance_id != 0) {
                                            source_voices[src.instance_id] = vr.value();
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
                    vm_status = "LeanCLR (no-JIT) running";
                    boot_step("loop:entered");
                }
            }
        }
    }
#else
    vm_status = "LeanCLR not compiled into this APK";
#endif

    auto ensure_gpu_texture = [&](const std::string& fkey,
                                  int64_t pid) -> const GpuTextureEntry* {
#if defined(PROSCENIA_HAS_GLES)
        if (!render_ready || !assets || fkey.empty() || pid == 0) return nullptr;
        const std::string key = fkey + "#" + std::to_string(pid);
        if (auto it = gpu_textures.find(key); it != gpu_textures.end()) {
            it->second.last_frame = frame_idx;
            return &it->second;
        }
        if (failed_textures.contains(key)) return nullptr;
        auto sf_r = assets->load_file(fkey);
        if (!sf_r) {
            ++tex_failed;
            __android_log_print(ANDROID_LOG_WARN, kLogTag, "TEX load_file fail %s: %s", key.c_str(),
                                sf_r.error().message.c_str());
            failed_textures.insert(key);
            return nullptr;
        }
        auto ref_r = assets->find_object(*sf_r.value(), pid);
        if (!ref_r || (ref_r.value().object && ref_r.value().object->class_id != 28)) {
            ++tex_failed;
            __android_log_print(ANDROID_LOG_WARN, kLogTag, "TEX find_object fail %s", key.c_str());
            failed_textures.insert(key);
            return nullptr;
        }
        auto meta_r = proscenia::decode_texture2d_meta(ref_r.value().payload,
                                                       sf_r.value()->file.unity_version,
                                                       sf_r.value()->file.header.big_endian);
        if (!meta_r || meta_r.value().width < 1 || meta_r.value().height < 1 ||
            meta_r.value().width > 8192 || meta_r.value().height > 8192) {
            ++tex_failed;
            __android_log_print(ANDROID_LOG_WARN, kLogTag, "TEX meta fail %s ok=%d %dx%d fmt=%d",
                                key.c_str(), meta_r ? 1 : 0, meta_r ? meta_r.value().width : -1,
                                meta_r ? meta_r.value().height : -1,
                                meta_r ? meta_r.value().texture_format : -1);
            failed_textures.insert(key);
            return nullptr;
        }
        auto dec_r = assets->decode_texture_rgba8(*sf_r.value(), meta_r.value(),
                                                  ref_r.value().payload);
        if (!dec_r) {
            ++tex_failed;
            last_diag_err = "TEX " + meta_r.value().name + ": " + dec_r.error().message;
            __android_log_print(ANDROID_LOG_WARN, kLogTag, "TEX fail %s (%s): %s", key.c_str(),
                                meta_r.value().name.c_str(), dec_r.error().message.c_str());
            failed_textures.insert(key);
            return nullptr;
        }
        auto th_r = renderer.create_texture_rgba8(dec_r.value().width, dec_r.value().height,
                                                  dec_r.value().pixels);
        if (!th_r) {
            ++tex_failed;
            __android_log_print(ANDROID_LOG_WARN, kLogTag, "TEX gl upload fail %s (%ux%u): %s",
                                key.c_str(), dec_r.value().width, dec_r.value().height,
                                th_r.error().message.c_str());
            failed_textures.insert(key);
            return nullptr;
        }
        ++tex_uploaded;
        auto [it, _] = gpu_textures.emplace(
            key, GpuTextureEntry{th_r.value(), dec_r.value().width, dec_r.value().height,
                                 frame_idx});
        return &it->second;
#else
        (void)fkey;
        (void)pid;
        return nullptr;
#endif
    };

    auto ensure_gpu_texture_obj =
        [&](const proscenia::NativeAssetObject* tex_nat) -> const GpuTextureEntry* {
#if defined(PROSCENIA_HAS_GLES)
        if (!render_ready || !tex_nat) return nullptr;
        if (!tex_nat->runtime_rgba.empty() && tex_nat->rt_width > 0 && tex_nat->rt_height > 0) {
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
            auto th_r = renderer.create_texture_rgba8(
                static_cast<uint32_t>(tex_nat->rt_width),
                static_cast<uint32_t>(tex_nat->rt_height), upload_pixels);
            if (!th_r) {
                ++tex_failed;
                return nullptr;
            }
            ++tex_uploaded;
            auto [it, _] = gpu_textures.emplace(
                key, GpuTextureEntry{th_r.value(), static_cast<uint32_t>(tex_nat->rt_width),
                                     static_cast<uint32_t>(tex_nat->rt_height), frame_idx});
            return &it->second;
        }
        return ensure_gpu_texture(tex_nat->file_key, tex_nat->path_id);
#else
        (void)tex_nat;
        return nullptr;
#endif
    };

    auto get_or_create_text_tex = [&](const std::string& raw_text, float px_size, uint32_t max_w,
                                      uint32_t max_h, int32_t horiz_align,
                                      const proscenia::NativeAssetObject* font_nat)
        -> const GpuTextureEntry* {
#if defined(PROSCENIA_HAS_GLES)
        if (!render_ready) return nullptr;
        const std::string clean = strip_rich_text_tags(raw_text);
        if (clean.empty()) return nullptr;
        const std::string font_key = font_nat ? normalize_font_key(font_nat->name_utf8) : std::string{};
        const std::string use_font = registered_fonts.contains(font_key) ? font_key : std::string{};
        const uint32_t bucket_px =
            static_cast<uint32_t>(std::clamp(std::round(px_size), 10.0f, 160.0f));
        const uint32_t bucket_w = std::max<uint32_t>(32u, (max_w + 15u) & ~15u);
        const uint32_t bucket_h = std::max<uint32_t>(24u, (max_h + 15u) & ~15u);
        const std::string key = use_font + ":" + std::to_string(bucket_px) + ":" +
                                std::to_string(horiz_align) + ":" + std::to_string(bucket_w) +
                                "x" + std::to_string(bucket_h) + ":" + clean;
        if (auto it = text_textures.find(key); it != text_textures.end()) {
            it->second.last_frame = frame_idx;
            return &it->second;
        }
        if (text_textures.size() > 512u) {
            for (const auto& [_, e] : text_textures) {
                renderer.destroy_texture(e.handle);
            }
            text_textures.clear();
        }
        std::vector<uint8_t> pixels;
        uint32_t tw = 0, th = 0;
        if (!rasterize_text_android(clean, static_cast<float>(bucket_px), bucket_w, bucket_h,
                                    horiz_align, use_font, tw, th, pixels)) {
            return nullptr;
        }
        auto th_r = renderer.create_texture_rgba8(tw, th, pixels);
        if (!th_r) return nullptr;
        auto [it, _] = text_textures.emplace(key, GpuTextureEntry{th_r.value(), tw, th, frame_idx});
        return &it->second;
#else
        (void)raw_text;
        (void)px_size;
        (void)max_w;
        (void)max_h;
        (void)horiz_align;
        (void)font_nat;
        return nullptr;
#endif
    };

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
           << " | BgM: " << bg_materials.size() << "\n";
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
    proscenia::Rect active_slider_rect{};
    int32_t active_slider_dir = 0;
    std::vector<const proscenia::NativeAssetObject*> active_pointer_comps;
    std::vector<TouchEvent> deferred_touches;
    auto last_t = std::chrono::steady_clock::now();
    auto last_status_t = last_t;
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
                    active_pointer_comps.clear();
                    obj_bridge->set_mouse_button(0, true);
                    for (auto it = ui_hits.rbegin(); it != ui_hits.rend(); ++it) {
                        if (gx < it->rect.x || gx > it->rect.x + it->rect.width ||
                            gy < it->rect.y || gy > it->rect.y + it->rect.height) {
                            continue;
                        }
                        if (!it->comp) {
                            break;
                        }
                        const auto* hit_go = it->comp->owner_go;
                        const proscenia::NativeAssetObject* primary_comp = nullptr;
                        proscenia::Rect primary_vrc = it->value_rect;
                        bool primary_slider = false;
                        int32_t primary_sdir = 0;
                        if (!it->is_pointer_only) {
                            primary_comp = it->comp;
                            primary_slider = it->is_slider;
                            primary_sdir = it->slider_dir;
                        } else if (hit_go) {
                            for (auto it2 = it; it2 != ui_hits.rend(); ++it2) {
                                if (!it2->comp || it2->comp->owner_go != hit_go) break;
                                if (!it2->is_pointer_only &&
                                    gx >= it2->rect.x && gx <= it2->rect.x + it2->rect.width &&
                                    gy >= it2->rect.y && gy <= it2->rect.y + it2->rect.height) {
                                    primary_comp = it2->comp;
                                    primary_vrc = it2->value_rect;
                                    primary_slider = it2->is_slider;
                                    primary_sdir = it2->slider_dir;
                                    break;
                                }
                            }
                        }
                        char cbuf[256] = {};
                        proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
                        if (primary_comp) {
                            bool ok = false;
                            if (primary_slider) {
                                active_slider_comp = primary_comp;
                                active_slider_rect = primary_vrc;
                                active_slider_dir = primary_sdir;
                                const bool has_span = (primary_sdir == 2 || primary_sdir == 3)
                                                          ? (active_slider_rect.height > 1.0f)
                                                          : (active_slider_rect.width > 1.0f);
                                if (has_span) {
                                    const float vnorm = compute_slider_norm(
                                        active_slider_rect, primary_sdir, gx, gy);
                                    ok = obj_bridge->invoke_slider_set(script_host, primary_comp,
                                                                       vnorm, &cerr);
                                }
                            } else {
                                ok = obj_bridge->invoke_button_click(script_host, primary_comp,
                                                                     &cerr);
                            }
                            if (ok) ++click_count;
                            if (hit_go) {
                                for (const auto* sib : hit_go->components) {
                                    if (!sib || !sib->enabled || !sib->is_pointer_handler) continue;
                                    cbuf[0] = '\0';
                                    (void)obj_bridge->invoke_pointer_handler(script_host, sib,
                                                                             &cerr, 0x3u);
                                    active_pointer_comps.push_back(sib);
                                }
                            }
                            break;
                        }
                        if (hit_go) {
                            for (const auto* sib : hit_go->components) {
                                if (!sib || !sib->enabled || !sib->is_pointer_handler) continue;
                                cbuf[0] = '\0';
                                const bool ok = obj_bridge->invoke_pointer_handler(
                                    script_host, sib, &cerr, 0x3u);
                                active_pointer_comps.push_back(sib);
                                if (ok) ++click_count;
                            }
                            break;
                        }
                        const bool ok = obj_bridge->invoke_pointer_handler(script_host, it->comp,
                                                                           &cerr, 0x3u);
                        active_pointer_comps.push_back(it->comp);
                        if (ok) ++click_count;
                        break;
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
                    for (const auto* pc : active_pointer_comps) {
                        bool still_live = false;
                        for (const auto& h : ui_hits) {
                            if (h.comp == pc) {
                                still_live = true;
                                break;
                            }
                        }
                        if (!still_live) {
                            for (const auto& up : obj_bridge->objects()) {
                                if (up.get() == pc) {
                                    still_live = true;
                                    break;
                                }
                            }
                        }
                        if (!still_live) continue;
                        char cbuf[256] = {};
                        proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
                        (void)obj_bridge->invoke_pointer_handler(script_host, pc, &cerr, 0xCu);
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

            (void)runtime->step_frame(dt);
            obj_bridge->pump_async_operations(script_host);
            obj_bridge->awaken_instantiated_behaviours(script_host);
            obj_bridge->tick_behaviour_update(script_host);
            obj_bridge->tick_coroutines(script_host, dt);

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

            for (const auto& req : tex_queue) {
                const auto* entry = req.tex_ptr
                                        ? ensure_gpu_texture_obj(req.tex_ptr)
                                        : ensure_gpu_texture(req.file_key, req.path_id);
                const std::string_view pname = obj_bridge->shader_prop_name(req.name_id);
                const bool is_bg_slot =
                    (pname == "_MainTex" || pname == "_TransitionTex" || pname.empty());
                if (entry && is_bg_slot && entry->width >= 256u && entry->height >= 256u) {
                    if (entry->width >= 640u || active_bg_key.empty()) {
                        active_bg_key = req.file_key.empty()
                                            ? ("rt#" + std::to_string(
                                                           req.tex_ptr ? req.tex_ptr->instance_id : 0) +
                                               "#" +
                                               std::to_string(
                                                   req.tex_ptr ? req.tex_ptr->runtime_tex_gen : 0))
                                            : (req.file_key + "#" + std::to_string(req.path_id));
                        if (req.mat_ptr &&
                            std::find(bg_materials.begin(), bg_materials.end(), req.mat_ptr) ==
                                bg_materials.end()) {
                            bg_materials.push_back(req.mat_ptr);
                        }
                    }
                }
            }
            tex_queue.clear();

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

            auto draw_bg_tex = [&](const GpuTextureEntry& tex, const proscenia::Color& col) {
                if (tex.width == 0u || tex.height == 0u) return;
                const float src_aspect =
                    static_cast<float>(tex.width) / static_cast<float>(tex.height);
                const float dst_aspect = vw / vh;
                const float mismatch = std::max(src_aspect / dst_aspect, dst_aspect / src_aspect);
                float qw = vw, qh = vh, qx = 0.0f, qy = 0.0f;
                // Visual novel backgrounds close to the target aspect (e.g. 1.46:1 / 3:2 / 4:3
                // inside 16:9) use cover scaling so there are no inner pillarboxes or stale edges.
                const bool use_cover = (mismatch <= 1.6f);
                if (use_cover ? (src_aspect > dst_aspect) : (src_aspect < dst_aspect)) {
                    qw = vh * src_aspect;
                    qx = (vw - qw) * 0.5f;
                } else {
                    qh = vw / src_aspect;
                    qy = (vh - qh) * 0.5f;
                }
                renderer.draw_quad(proscenia::QuadDrawCmd{
                    tex.handle, proscenia::Rect{qx, qy, qw, qh},
                    proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f}, col});
            };

            bool drew_any = false;
            bool in_game_rt = false;
            if (game_booted && obj_bridge && script_host) {
                auto draw_bg_and_sprites = [&]() {
                if (!bg_materials.empty()) {
                    struct ResolvedBg {
                        const GpuTextureEntry* main_e = nullptr;
                        const GpuTextureEntry* trans_e = nullptr;
                        float progress = 0.0f;
                        proscenia::Color tint{1.0f, 1.0f, 1.0f, 1.0f};
                    };
                    std::vector<ResolvedBg> layers;
                    layers.reserve(bg_materials.size());
                    size_t start_idx = 0;
                    for (const auto* mat : bg_materials) {
                        const auto* main_nat = obj_bridge->get_material_texture(mat, "_MainTex");
                        const auto* trans_nat =
                            obj_bridge->get_material_texture(mat, "_TransitionTex");
                        const float progress = std::clamp(
                            obj_bridge->get_material_float(mat, "_TransitionProgress")
                                .value_or(0.0f),
                            0.0f, 1.0f);
                        auto tint_opt = obj_bridge->get_material_color(mat, "_TintColor");
                        if (!tint_opt) tint_opt = obj_bridge->get_material_color(mat, "_Color");
                        proscenia::Color tint =
                            tint_opt.value_or(proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f});
                        if (!tint_opt) {
                            if (auto op = obj_bridge->get_material_float(mat, "_Opacity")) {
                                tint.a = std::clamp(op.value(), 0.0f, 1.0f);
                            }
                        }
                        tint.a = std::clamp(tint.a, 0.0f, 1.0f);
                        if (tint.a <= 0.002f) continue;
                        const auto* main_e = main_nat ? ensure_gpu_texture_obj(main_nat) : nullptr;
                        const auto* trans_e =
                            trans_nat ? ensure_gpu_texture_obj(trans_nat) : nullptr;
                        if (!main_e && !trans_e) continue;
                        const bool covers_full =
                            tint.a >= 0.998f &&
                            ((trans_e && progress >= 0.999f) || (main_e && progress <= 0.001f));
                        if (covers_full) {
                            const auto* active_e =
                                (trans_e && progress >= 0.999f) ? trans_e : main_e;
                            const float sa = static_cast<float>(active_e->width) /
                                             static_cast<float>(std::max<uint32_t>(1u, active_e->height));
                            const float da = vw / vh;
                            if (std::max(sa / da, da / sa) <= 1.6f) {
                                start_idx = layers.size();
                            }
                        }
                        layers.push_back(ResolvedBg{main_e, trans_e, progress, tint});
                    }
                    for (size_t li = start_idx; li < layers.size(); ++li) {
                        const auto& l = layers[li];
                        if (l.trans_e && l.progress >= 0.999f) {
                            draw_bg_tex(*l.trans_e, l.tint);
                            drew_any = true;
                        } else if (l.trans_e && l.progress > 0.001f) {
                            if (l.main_e) {
                                draw_bg_tex(*l.main_e,
                                            proscenia::Color{l.tint.r, l.tint.g, l.tint.b,
                                                             l.tint.a * (1.0f - l.progress)});
                                drew_any = true;
                            }
                            draw_bg_tex(*l.trans_e,
                                        proscenia::Color{l.tint.r, l.tint.g, l.tint.b,
                                                         l.tint.a * l.progress});
                            drew_any = true;
                        } else if (l.main_e) {
                            draw_bg_tex(*l.main_e, l.tint);
                            drew_any = true;
                        }
                    }
                } else if (!active_bg_key.empty()) {
                    if (auto it = gpu_textures.find(active_bg_key); it != gpu_textures.end()) {
                        draw_bg_tex(it->second, proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f});
                        drew_any = true;
                    }
                }

                // World-space 2D SpriteRenderer pass (class_id == 212) projected through the
                // highest-depth active orthographic Camera (default orthoSize=5.0).
                spr_quads_last = 0;
                {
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
                    float cam_x = 0.0f, cam_y = 0.0f, ortho_size = 5.0f;
                    bool found_cam = false;
                    float best_depth = -1e9f;
                    for (const auto& up : obj_bridge->objects()) {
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
                    for (const auto& up : obj_bridge->objects()) {
                        const auto* sr = up.get();
                        if (!sr || sr->class_id != 212 || !sr->renderer_enabled ||
                            !sr->owner_go || !is_hierarchy_active(sr->owner_go) ||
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
                                         [](const WorldSpriteItem& a, const WorldSpriteItem& b) {
                                             if (a.sr->sorting_layer_id !=
                                                 b.sr->sorting_layer_id) {
                                                 return a.sr->sorting_layer_id <
                                                        b.sr->sorting_layer_id;
                                             }
                                             if (a.sr->sorting_order != b.sr->sorting_order) {
                                                 return a.sr->sorting_order < b.sr->sorting_order;
                                             }
                                             return a.wz > b.wz;
                                         });
                        const float px_per_unit = vh / (2.0f * ortho_size);
                        for (const auto& ws : world_sprites) {
                            const auto* sp = ws.sr->sr_sprite;
                            const auto* te = ensure_gpu_texture_obj(sp->sprite_texture);
                            if (!te) {
                                te = ensure_gpu_texture(sp->sprite_tex_file_key,
                                                        sp->sprite_tex_path_id);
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
                            renderer.draw_quad(proscenia::QuadDrawCmd{
                                te->handle, proscenia::Rect{qx, qy, sw_px, sh_px}, uv,
                                ws.sr->sr_color, ws.rot});
                            ++spr_quads_last;
                            drew_any = true;
                        }
                    }
                }
                }; // end draw_bg_and_sprites

                // World-space 2D MeshRenderer pass (class_id == 23, e.g. Live2D Cubism / Spine)
                // with pooled R8 clipping masks and draw_indexed_triangles_ex blending.
                mesh_draws_last = 0;
                {
                    struct CamInfo {
                        const proscenia::NativeAssetObject* cam = nullptr;
                        double cx = 0.0, cy = 0.0;
                        float ortho_size = 5.0f, depth = 0.0f;
                        int32_t culling_mask = -1;
                        bool ortho = false;
                    };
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
                    std::vector<CamInfo> active_cams;
                    for (const auto& up : obj_bridge->objects()) {
                        const auto* c = up.get();
                        if (!c || c->class_id != 20 || !c->enabled ||
                            !is_hierarchy_active(c->owner_go)) {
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
                    auto lookup_cm = [&](proscenia_vm_class_t ccls) -> const CubismMethodCache& {
                        auto it = cubism_mcache.find(ccls);
                        if (it != cubism_mcache.end()) return it->second;
                        CubismMethodCache mc{};
                        auto fm = [&](const char* mn, proscenia_vm_method_t& dst) {
                            (void)script_host->vtable->find_method(script_host, ccls, mn, 0u, &dst);
                        };
                        fm("get_Mesh", mc.get_mesh);
                        fm("get_MainTexture", mc.get_main_tex);
                        fm("get_Opacity", mc.get_opacity);
                        fm("get_Color", mc.get_color);
                        fm("get_MultiplyColor", mc.get_mult_color);
                        fm("get_ScreenColor", mc.get_screen_color);
                        fm("get_SortingOrder", mc.get_sorting_order);
                        fm("get_BlendAdditive", mc.get_blend_add);
                        fm("get_MultiplyBlend", mc.get_blend_mult);
                        fm("get_IsInverted", mc.get_is_inverted);
                        fm("get_Masks", mc.get_masks);
                        return cubism_mcache.emplace(ccls, mc).first->second;
                    };
                    auto query_cubism_drawable =
                        [&](const proscenia::NativeAssetObject* go,
                            const proscenia::NativeAssetObject*& out_mesh,
                            const proscenia::NativeAssetObject*& out_tex,
                            std::optional<float>& out_opacity,
                            std::optional<proscenia::Color>& out_color,
                            proscenia::Color& out_multiply, proscenia::Color& out_screen,
                            std::optional<int32_t>& out_blend, std::optional<int32_t>& out_sort,
                            bool& out_invert_mask,
                            std::vector<const proscenia::NativeAssetObject*>& out_masks) {
                            if (!go || !script_host || !script_host->vtable ||
                                !script_host->vtable->resolve_handle ||
                                !script_host->vtable->get_object_class ||
                                !script_host->vtable->find_method ||
                                !script_host->vtable->invoke_method ||
                                !script_host->vtable->get_field_ptr) {
                                return;
                            }
                            char eb[128] = {};
                            proscenia_error_buf_t e{eb, sizeof(eb)};
                            for (const auto* cc : go->components) {
                                if (!cc || cc->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
                                const bool is_rend =
                                    (cc->script_full_name.find("CubismRenderer") !=
                                     std::string::npos);
                                const bool is_draw =
                                    (cc->script_full_name.find("CubismDrawable") !=
                                     std::string::npos);
                                if (!is_rend && !is_draw) continue;
                                proscenia_vm_object_t co = PROSCENIA_VM_HANDLE_NULL;
                                proscenia_vm_class_t ccls = PROSCENIA_VM_HANDLE_NULL;
                                if (script_host->vtable->resolve_handle(script_host, cc->gc_handle,
                                                                        &co) !=
                                        PROSCENIA_SCRIPT_OK ||
                                    !co ||
                                    script_host->vtable->get_object_class(script_host, co, &ccls) !=
                                        PROSCENIA_SCRIPT_OK ||
                                    !ccls) {
                                    continue;
                                }
                                const auto& cm = lookup_cm(ccls);
                                auto call_obj_nat =
                                    [&](proscenia_vm_method_t mm)
                                    -> const proscenia::NativeAssetObject* {
                                    if (!mm) return nullptr;
                                    proscenia_value_t rv{};
                                    if (script_host->vtable->invoke_method(script_host, mm, co, 0u,
                                                                           nullptr, &rv, &e) !=
                                            PROSCENIA_SCRIPT_OK ||
                                        rv.kind != PROSCENIA_VAL_OBJECT || !rv.as.obj) {
                                        return nullptr;
                                    }
                                    void* cp = nullptr;
                                    if (script_host->vtable->get_field_ptr(script_host, rv.as.obj,
                                                                           "m_CachedPtr", &cp) !=
                                            PROSCENIA_SCRIPT_OK ||
                                        !cp) {
                                        return nullptr;
                                    }
                                    return obj_bridge->find_native(cp);
                                };
                                auto call_bool =
                                    [&](proscenia_vm_method_t mm) -> std::optional<bool> {
                                    proscenia_value_t rv{};
                                    if (mm &&
                                        script_host->vtable->invoke_method(script_host, mm, co, 0u,
                                                                           nullptr, &rv, &e) ==
                                            PROSCENIA_SCRIPT_OK &&
                                        rv.kind == PROSCENIA_VAL_BOOL) {
                                        return rv.as.b != 0;
                                    }
                                    return std::nullopt;
                                };
                                auto call_i32 =
                                    [&](proscenia_vm_method_t mm) -> std::optional<int32_t> {
                                    proscenia_value_t rv{};
                                    if (mm &&
                                        script_host->vtable->invoke_method(script_host, mm, co, 0u,
                                                                           nullptr, &rv, &e) ==
                                            PROSCENIA_SCRIPT_OK &&
                                        rv.kind == PROSCENIA_VAL_I32) {
                                        return rv.as.i32;
                                    }
                                    return std::nullopt;
                                };
                                auto call_f32 =
                                    [&](proscenia_vm_method_t mm) -> std::optional<float> {
                                    proscenia_value_t rv{};
                                    if (mm &&
                                        script_host->vtable->invoke_method(script_host, mm, co, 0u,
                                                                           nullptr, &rv, &e) ==
                                            PROSCENIA_SCRIPT_OK &&
                                        rv.kind == PROSCENIA_VAL_F32) {
                                        return rv.as.f32;
                                    }
                                    return std::nullopt;
                                };
                                auto call_col =
                                    [&](proscenia_vm_method_t mm) -> std::optional<proscenia::Color> {
                                    proscenia_value_t rv{};
                                    if (mm &&
                                        script_host->vtable->invoke_method(script_host, mm, co, 0u,
                                                                           nullptr, &rv, &e) ==
                                            PROSCENIA_SCRIPT_OK &&
                                        rv.kind == PROSCENIA_VAL_VEC4) {
                                        return proscenia::Color{rv.as.v4.x, rv.as.v4.y, rv.as.v4.z,
                                                                rv.as.v4.w};
                                    }
                                    return std::nullopt;
                                };
                                if (is_rend) {
                                    if (!out_opacity) out_opacity = call_f32(cm.get_opacity);
                                    if (out_opacity.has_value() && *out_opacity <= 0.005f) {
                                        return;
                                    }
                                    if (!out_mesh) out_mesh = call_obj_nat(cm.get_mesh);
                                    if (!out_tex) out_tex = call_obj_nat(cm.get_main_tex);
                                    if (!out_mesh || !out_tex || out_tex->class_id != 28) {
                                        return;
                                    }
                                    if (!out_color) out_color = call_col(cm.get_color);
                                    if (auto mc = call_col(cm.get_mult_color)) out_multiply = *mc;
                                    if (auto sc = call_col(cm.get_screen_color)) out_screen = *sc;
                                    if (!out_sort) {
                                        if (auto so = call_i32(cm.get_sorting_order);
                                            so && *so != 0) {
                                            out_sort = *so;
                                        }
                                    }
                                } else if (is_draw) {
                                    if (out_opacity.has_value() && *out_opacity <= 0.005f) {
                                        return;
                                    }
                                    if (auto dit = cubism_dcache.find(go);
                                        dit != cubism_dcache.end()) {
                                        if (!out_blend) out_blend = dit->second.blend;
                                        out_invert_mask = dit->second.invert_mask;
                                        out_masks = dit->second.mask_gos;
                                        continue;
                                    }
                                    CubismDrawStaticCache dc{};
                                    if (call_bool(cm.get_blend_add).value_or(false)) {
                                        dc.blend = 1;
                                    } else if (call_bool(cm.get_blend_mult).value_or(false)) {
                                        dc.blend = 2;
                                    }
                                    dc.invert_mask =
                                        call_bool(cm.get_is_inverted).value_or(false);
                                    if (script_host->vtable->get_array_data && cm.get_masks) {
                                        proscenia_value_t rv{};
                                        if (script_host->vtable->invoke_method(
                                                script_host, cm.get_masks, co, 0u, nullptr, &rv,
                                                &e) == PROSCENIA_SCRIPT_OK &&
                                            rv.kind == PROSCENIA_VAL_OBJECT && rv.as.obj) {
                                            const void* adata = nullptr;
                                            size_t alen = 0, esz = 0;
                                            if (script_host->vtable->get_array_data(
                                                    script_host, rv.as.obj, &adata, &alen, &esz) ==
                                                    PROSCENIA_SCRIPT_OK &&
                                                adata && alen > 0 && esz == sizeof(uint64_t)) {
                                                const auto* objs =
                                                    static_cast<const proscenia_vm_object_t*>(
                                                        adata);
                                                for (size_t k = 0; k < alen; ++k) {
                                                    if (!objs[k]) continue;
                                                    void* cp = nullptr;
                                                    if (script_host->vtable->get_field_ptr(
                                                            script_host, objs[k], "m_CachedPtr",
                                                            &cp) == PROSCENIA_SCRIPT_OK &&
                                                        cp) {
                                                        if (const auto* dnat =
                                                                obj_bridge->find_native(cp)) {
                                                            if (dnat->owner_go) {
                                                                dc.mask_gos.push_back(
                                                                    dnat->owner_go);
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    if (!out_blend) out_blend = dc.blend;
                                    out_invert_mask = dc.invert_mask;
                                    out_masks = dc.mask_gos;
                                    cubism_dcache.emplace(go, std::move(dc));
                                }
                            }
                        };
                    std::vector<WorldMeshItem> world_meshes;
                    if (!active_cams.empty()) {
                        for (const auto& up : obj_bridge->objects()) {
                            const auto* mr = up.get();
                            if (!mr || mr->class_id != 23 || !mr->renderer_enabled ||
                                !is_hierarchy_active(mr->owner_go)) {
                                continue;
                            }
                            const auto* mesh_nat = obj_bridge->find_mesh_filter_mesh(mr->owner_go);
                            const auto* mat = obj_bridge->get_renderer_material(mr);
                            const auto* tex = obj_bridge->get_renderer_texture(mr, "_MainTex");
                            std::optional<float> opt_op =
                                obj_bridge->get_renderer_float(mr, "_Opacity");
                            if (opt_op.has_value() && *opt_op <= 0.005f) continue;
                            if (!mesh_nat || !tex) {
                                if (auto mit = cubism_miss_until.find(mr);
                                    mit != cubism_miss_until.end() && frame_idx < mit->second) {
                                    continue;
                                }
                            }
                            std::optional<proscenia::Color> opt_col =
                                obj_bridge->get_renderer_color(mr, "_Color");
                            proscenia::Color mult_col =
                                obj_bridge->get_renderer_color(mr, "_MultiplyColor")
                                    .value_or(proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f});
                            proscenia::Color scr_col =
                                obj_bridge->get_renderer_color(mr, "_ScreenColor")
                                    .value_or(proscenia::Color{0.0f, 0.0f, 0.0f, 0.0f});
                            std::optional<int32_t> opt_blend;
                            std::optional<int32_t> opt_sort;
                            bool invert_mask = false;
                            std::vector<const proscenia::NativeAssetObject*> mask_gos;
                            query_cubism_drawable(mr->owner_go, mesh_nat, tex, opt_op, opt_col,
                                                  mult_col, scr_col, opt_blend, opt_sort,
                                                  invert_mask, mask_gos);
                            if (!mesh_nat || !tex || tex->class_id != 28) {
                                cubism_miss_until[mr] = frame_idx + 30;
                                continue;
                            }
                            cubism_miss_until.erase(mr);
                            const auto* md = obj_bridge->get_mesh_data(mesh_nat);
                            if (!md || md->positions.empty() || md->indices.size() < 3u) continue;
                            const float opacity = opt_op.value_or(1.0f);
                            if (opacity <= 0.005f) continue;
                            const std::string mlow = mat ? to_lower_ascii(mat->name_utf8) : "";
                            if (mlow == "mask" || mlow.find("maskbuffer") != std::string::npos) {
                                continue;
                            }
                            proscenia::BlendMode blend = proscenia::BlendMode::Alpha;
                            if (opt_blend.has_value()) {
                                if (opt_blend.value() == 1) blend = proscenia::BlendMode::Additive;
                                else if (opt_blend.value() == 2)
                                    blend = proscenia::BlendMode::Multiply;
                                else if (opt_blend.value() == 3)
                                    blend = proscenia::BlendMode::Screen;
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
                                mr, md, tex, chosen, compute_world_mat4d(mr->owner_go), opacity,
                                opt_sort.value_or(mr->sorting_order), col, mult_col, scr_col, blend,
                                invert_mask, std::move(mask_gos), proscenia::kNullTextureHandle});
                        }
                    }
                    // Collect & sort world-space 2D meshes; draw them interleaved with root Canvases below.
                    std::vector<proscenia::Vertex2D> mesh_verts;
                    struct MaskGroup {
                        const proscenia::NativeAssetObject* cam_obj = nullptr;
                        CamInfo cam{};
                        std::vector<const proscenia::NativeAssetObject*> mask_gos;
                        proscenia::TextureHandle rt = proscenia::kNullTextureHandle;
                    };
                    std::vector<MaskGroup> mask_groups;
                    if (!world_meshes.empty()) {
                        std::stable_sort(world_meshes.begin(), world_meshes.end(),
                                         [](const WorldMeshItem& a, const WorldMeshItem& b) {
                                             if (std::fabs(a.cam.depth - b.cam.depth) > 1e-4f) {
                                                 return a.cam.depth < b.cam.depth;
                                             }
                                             if (a.mr->sorting_layer_id !=
                                                 b.mr->sorting_layer_id) {
                                                 return a.mr->sorting_layer_id <
                                                        b.mr->sorting_layer_id;
                                             }
                                             if (a.sort_order != b.sort_order) {
                                                 return a.sort_order < b.sort_order;
                                             }
                                             const double az = a.world.wz();
                                             const double bz = b.world.wz();
                                             if (std::fabs(az - bz) > 1e-9) return az > bz;
                                             return a.mr->instance_id < b.mr->instance_id;
                                         });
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
                                mask_groups.push_back(MaskGroup{wm.cam.cam, wm.cam, wm.mask_gos,
                                                                proscenia::kNullTextureHandle});
                            }
                            wm.mask_rt = static_cast<proscenia::TextureHandle>(slot + 1u);
                        }
                        if (!mask_groups.empty()) {
                            while (mask_rt_pool.size() < mask_groups.size()) {
                                mask_rt_pool.push_back(proscenia::kNullTextureHandle);
                                mask_rt_sizes.emplace_back(0u, 0u);
                            }
                            for (size_t gi = 0; gi < mask_groups.size(); ++gi) {
                                auto& grp = mask_groups[gi];
                                const auto* rt_nat =
                                    grp.cam.cam ? grp.cam.cam->cam_target_texture : nullptr;
                                const uint32_t mt_w =
                                    (rt_nat && rt_nat->class_id == 84 && rt_nat->rt_width > 0)
                                        ? static_cast<uint32_t>(
                                              std::clamp(rt_nat->rt_width, 1, 2048))
                                        : game_w;
                                const uint32_t mt_h =
                                    (rt_nat && rt_nat->class_id == 84 && rt_nat->rt_height > 0)
                                        ? static_cast<uint32_t>(
                                              std::clamp(rt_nat->rt_height, 1, 2048))
                                        : game_h;
                                if (mask_rt_pool[gi] == proscenia::kNullTextureHandle ||
                                    mask_rt_sizes[gi].first != mt_w ||
                                    mask_rt_sizes[gi].second != mt_h) {
                                    if (mask_rt_pool[gi] != proscenia::kNullTextureHandle) {
                                        renderer.destroy_texture(mask_rt_pool[gi]);
                                        mask_rt_pool[gi] = proscenia::kNullTextureHandle;
                                    }
                                    auto rtr = renderer.create_render_target(mt_w, mt_h, true);
                                    if (rtr) {
                                        mask_rt_pool[gi] = rtr.value();
                                        mask_rt_sizes[gi] = {mt_w, mt_h};
                                    }
                                }
                                grp.rt = mask_rt_pool[gi];
                                if (grp.rt == proscenia::kNullTextureHandle ||
                                    !renderer.begin_render_target(
                                        grp.rt, true, proscenia::Color{0.0f, 0.0f, 0.0f, 0.0f})) {
                                    grp.rt = proscenia::kNullTextureHandle;
                                    continue;
                                }
                                const double mvw = static_cast<double>(mt_w);
                                const double mvh = static_cast<double>(mt_h);
                                const double ppu = mvh / (2.0 * static_cast<double>(grp.cam.ortho_size));
                                for (const auto* mgo : grp.mask_gos) {
                                    if (!mgo) continue;
                                    const auto* mm_nat = obj_bridge->find_mesh_filter_mesh(mgo);
                                    const proscenia::NativeAssetObject* mtex = nullptr;
                                    for (const auto* cc : mgo->components) {
                                        if (cc && cc->class_id == 23) {
                                            mtex = obj_bridge->get_renderer_texture(cc, "_MainTex");
                                            break;
                                        }
                                    }
                                    if (!mm_nat || !mtex) {
                                        std::optional<float> dop;
                                        std::optional<proscenia::Color> dcol;
                                        proscenia::Color dmc{1, 1, 1, 1}, dsc{0, 0, 0, 0};
                                        std::optional<int32_t> dbm, dso;
                                        bool dinv = false;
                                        std::vector<const proscenia::NativeAssetObject*> dm;
                                        query_cubism_drawable(mgo, mm_nat, mtex, dop, dcol, dmc,
                                                              dsc, dbm, dso, dinv, dm);
                                    }
                                    if (!mm_nat || !mtex || mtex->class_id != 28) continue;
                                    const auto* mmd = obj_bridge->get_mesh_data(mm_nat);
                                    if (!mmd || mmd->positions.empty() ||
                                        mmd->indices.size() < 3u) {
                                        continue;
                                    }
                                    const auto* mte = ensure_gpu_texture_obj(mtex);
                                    if (!mte) {
                                        mte = ensure_gpu_texture(mtex->file_key, mtex->path_id);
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
                                        const float sx = static_cast<float>(
                                            mvw * 0.5 + (wx - grp.cam.cx) * ppu);
                                        const float sy = static_cast<float>(
                                            mvh * 0.5 - (wy - grp.cam.cy) * ppu);
                                        const float u = has_uv ? mmd->uvs[vi].x : 0.0f;
                                        const float v = has_uv ? (1.0f - mmd->uvs[vi].y) : 0.0f;
                                        mesh_verts[vi] = proscenia::Vertex2D{
                                            sx, sy, u, v, proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f}};
                                    }
                                    renderer.draw_indexed_triangles_ex(
                                        mte->handle, mesh_verts, mmd->indices,
                                        proscenia::Draw2DOptions{});
                                }
                                renderer.end_render_target();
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
                    }
                    auto draw_world_mesh_to = [&](const WorldMeshItem& wm, float tw, float th) {
                        const auto* te = ensure_gpu_texture_obj(wm.tex);
                        if (!te) {
                            te = ensure_gpu_texture(wm.tex->file_key, wm.tex->path_id);
                        }
                        if (!te) return;
                        const double ppu = static_cast<double>(th) /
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
                                static_cast<float>(static_cast<double>(tw) * 0.5 + (wx - wm.cam.cx) * ppu);
                            const float sy =
                                static_cast<float>(static_cast<double>(th) * 0.5 - (wy - wm.cam.cy) * ppu);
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
                        renderer.draw_indexed_triangles_ex(te->handle, mesh_verts,
                                                           wm.md->indices, opts);
                        ++mesh_draws_last;
                        drew_any = true;
                    };
                    auto draw_world_mesh = [&](const WorldMeshItem& wm) {
                        draw_world_mesh_to(wm, vw, vh);
                    };

                    // Render offscreen Camera.targetTexture passes (e.g. Utage Live2D RenderTextureSpace).
                    for (const auto& ci : active_cams) {
                        const auto* rt_nat = ci.cam ? ci.cam->cam_target_texture : nullptr;
                        if (!rt_nat || rt_nat->class_id != 84) continue;
                        const uint32_t rt_w =
                            rt_nat->rt_width > 0
                                ? static_cast<uint32_t>(std::clamp(rt_nat->rt_width, 1, 2048))
                                : game_w;
                        const uint32_t rt_h =
                            rt_nat->rt_height > 0
                                ? static_cast<uint32_t>(std::clamp(rt_nat->rt_height, 1, 2048))
                                : game_h;
                        auto& entry = offscreen_rts[rt_nat];
                        if (entry.handle == proscenia::kNullTextureHandle ||
                            entry.width != rt_w || entry.height != rt_h) {
                            if (entry.handle != proscenia::kNullTextureHandle) {
                                renderer.destroy_texture(entry.handle);
                                entry.handle = proscenia::kNullTextureHandle;
                            }
                            if (auto rtr = renderer.create_render_target(rt_w, rt_h, false); rtr) {
                                entry.handle = rtr.value();
                                entry.width = rt_w;
                                entry.height = rt_h;
                            }
                        }
                        if (entry.handle == proscenia::kNullTextureHandle) continue;
                        entry.last_frame = frame_idx;
                        if (renderer.begin_render_target(
                                entry.handle, true, proscenia::Color{0.0f, 0.0f, 0.0f, 0.0f})) {
                            const size_t before_draws = mesh_draws_last;
                            int rt_candidates = 0;
                            for (const auto& wm : world_meshes) {
                                if (wm.cam.cam == ci.cam) {
                                    draw_world_mesh_to(wm, static_cast<float>(rt_w),
                                                       static_cast<float>(rt_h));
                                    ++rt_candidates;
                                }
                            }
                            renderer.end_render_target();
                            const size_t rt_actual = mesh_draws_last - before_draws;
                            static std::unordered_set<const void*> logged_rt;
                            if (rt_candidates > 0 && logged_rt.insert(rt_nat).second) {
                                __android_log_print(
                                    ANDROID_LOG_INFO, kLogTag,
                                    "[OFFSCREEN-RT] cam='%s' rt=%ux%u actual=%zu/%d ortho=%.2f",
                                    (ci.cam->owner_go ? ci.cam->owner_go->name_utf8.c_str() : "?"),
                                    rt_w, rt_h, rt_actual, rt_candidates, ci.ortho_size);
                            }
                        }
                    }
                    for (auto it = offscreen_rts.begin(); it != offscreen_rts.end();) {
                        if (frame_idx > it->second.last_frame + 600) {
                            renderer.destroy_texture(it->second.handle);
                            it = offscreen_rts.erase(it);
                        } else {
                            ++it;
                        }
                    }

                // Bind game-resolution RGBA8 render target after R8 mask pre-pass completes.
                if (game_rt != proscenia::kNullTextureHandle) {
                    in_game_rt = renderer.begin_render_target(
                        game_rt, true, proscenia::Color{0.0f, 0.0f, 0.0f, 1.0f});
                }
                draw_bg_and_sprites();
                // UGUI Canvas pass: CanvasScaler (cid=114), localScale, LayoutGroup,
                // ContentSizeFitter, Mask/RectMask2D scissor, Image/RawImage/9-slice/Filled,
                // ancestor CanvasGroup propagation, and deferred overrideSorting Canvases.
                std::vector<proscenia::UiQuadItem> ui_quads;
                std::vector<proscenia::Rect> scissor_stack;
                ui_hits.clear();
                uint64_t ui_quads_submitted = 0;
                txt_quads_last = 0;
                auto flush_ui_quads = [&]() {
                    if (!ui_quads.empty()) {
                        ui_quads_submitted += ui_quads.size();
                        proscenia::submit_ui_quads(renderer, ui_quads);
                        ui_quads.clear();
                        drew_any = true;
                    }
                };
                struct RootCanvasItem {
                    const proscenia::NativeAssetObject* cv = nullptr;
                    const proscenia::NativeAssetObject* go = nullptr;
                    float cam_depth = 0.0f;
                    int32_t sorting_layer_id = 0;
                    int32_t sorting_order = 0;
                    float sort_depth = 0.0f;
                    float anc_alpha = 1.0f;
                    bool anc_interact = true;
                    bool anc_blocks = true;
                };
                std::vector<RootCanvasItem> root_canvases;
                for (const auto& up : obj_bridge->objects()) {
                    const auto* obj = up.get();
                    if (!obj || obj->class_id != 223 || !obj->enabled || !obj->owner_go ||
                        !obj->owner_go->active_self || obj->owner_go->is_prefab_template) {
                        continue;
                    }
                    const auto* go = obj->owner_go;
                    bool has_cg = false;
                    bool touched_visible = false;
                    bool self_ignores_parent = false;
                    for (const auto* c : go->components) {
                        if (c && c->class_id == 225 && c->enabled) {
                            has_cg = true;
                            if (c->canvas_alpha_touched && c->canvas_alpha > 0.01f) {
                                touched_visible = true;
                            }
                            if (c->canvas_ignore_parent_groups) self_ignores_parent = true;
                        }
                    }
                    bool has_parent_canvas = false;
                    bool parent_inactive = false;
                    bool anc_has_cg = false;
                    bool anc_touched_visible = false;
                    bool ignore_higher = self_ignores_parent;
                    float anc_alpha = 1.0f;
                    bool anc_interact = true;
                    bool anc_blocks = true;
                    int d = 0;
                    const auto* tr = go->transform;
                    const auto* pgo = (tr && tr->parent) ? tr->parent->owner_go : nullptr;
                    while (pgo && d < 64) {
                        if (!pgo->active_self) {
                            parent_inactive = true;
                            break;
                        }
                        for (const auto* pc : pgo->components) {
                            if (!pc) continue;
                            if (pc->class_id == 223 && pc->enabled) {
                                has_parent_canvas = true;
                            }
                            if (pc->class_id == 225 && pc->enabled && !ignore_higher) {
                                anc_has_cg = true;
                                anc_alpha = proscenia::combine_canvas_group_alpha(
                                    anc_alpha, pc->canvas_alpha, pc->canvas_ignore_parent_groups);
                                anc_interact = pc->canvas_ignore_parent_groups
                                                   ? pc->canvas_interactable
                                                   : (anc_interact && pc->canvas_interactable);
                                anc_blocks = pc->canvas_ignore_parent_groups
                                                 ? pc->canvas_blocks_raycasts
                                                 : (anc_blocks && pc->canvas_blocks_raycasts);
                                if (pc->canvas_alpha_touched && pc->canvas_alpha > 0.01f) {
                                    anc_touched_visible = true;
                                }
                                if (pc->canvas_ignore_parent_groups) ignore_higher = true;
                            }
                        }
                        if (has_parent_canvas) break;
                        pgo = (pgo->transform && pgo->transform->parent)
                                  ? pgo->transform->parent->owner_go
                                  : nullptr;
                        ++d;
                    }
                    if (has_parent_canvas || parent_inactive) continue;
                    const bool any_cg = has_cg || anc_has_cg;
                    const bool any_touched_visible = (has_cg ? touched_visible : true) &&
                                                     (anc_has_cg ? anc_touched_visible : true) &&
                                                     (touched_visible || anc_touched_visible);
                    if (any_cg && !any_touched_visible && !go->is_prefab_template) continue;
                    if (anc_alpha <= 0.01f) continue;
                    float cam_depth = 0.0f;
                    if (obj->canvas_world_camera) {
                        cam_depth = obj->canvas_world_camera->cam_depth;
                    } else if (obj->canvas_render_mode == 0) {
                        cam_depth = 1.0e6f;
                    }
                    const float sort_depth =
                        (obj->canvas_render_mode == 1)
                            ? obj->canvas_plane_distance
                            : (tr ? tr->local_position.z : 0.0f);
                    root_canvases.push_back(RootCanvasItem{
                        obj, go, cam_depth, obj->canvas_sorting_layer_id,
                        obj->canvas_sorting_order, sort_depth, anc_alpha, anc_interact,
                        anc_blocks});
                }
                canvas_count_last = root_canvases.size();
                std::stable_sort(
                    root_canvases.begin(), root_canvases.end(),
                    [](const RootCanvasItem& a, const RootCanvasItem& b) {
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

                auto get_layout_elem = [](const proscenia::NativeAssetObject* go)
                    -> proscenia::LayoutElementSpec {
                    if (!go) return {};
                    for (const auto* c : go->components) {
                        if (c && c->enabled && c->layout_elem.has_element) {
                            return c->layout_elem;
                        }
                    }
                    return {};
                };

                float ui_scale = vh / 1080.0f;
                auto compute_rect_scaled = [&](const proscenia::NativeAssetObject* tr,
                                               const proscenia::Rect& parent_rect, float sx,
                                               float sy) -> proscenia::Rect {
                    return proscenia::solve_rect_transform(
                        parent_rect,
                        proscenia::UiRectInput{
                            tr->anchor_min, tr->anchor_max,
                            proscenia::Vec2{tr->anchored_position.x * sx,
                                            tr->anchored_position.y * sy},
                            proscenia::Vec2{tr->size_delta.x * sx, tr->size_delta.y * sy},
                            tr->pivot});
                };

                std::unordered_map<const proscenia::NativeAssetObject*, proscenia::Vec2> pref_memo;
                auto measure_preferred = [&](auto&& fn, const proscenia::NativeAssetObject* go,
                                             const proscenia::Rect& fallback_rect,
                                             int depth) -> proscenia::Vec2 {
                    if (!go || !go->active_self || depth > 20 || !go->transform ||
                        go->transform->class_id != 224) {
                        return proscenia::Vec2{0.0f, 0.0f};
                    }
                    if (auto it = pref_memo.find(go); it != pref_memo.end()) {
                        return it->second;
                    }
                    const auto* tr = go->transform;
                    const proscenia::LayoutElementSpec le = get_layout_elem(go);
                    const proscenia::LayoutGroupSpec* lg = nullptr;
                    for (const auto* c : go->components) {
                        if (c && c->enabled &&
                            c->layout_group.kind != proscenia::LayoutGroupKind::None) {
                            lg = &c->layout_group;
                            break;
                        }
                    }
                    const bool stretched_x = std::fabs(tr->anchor_max.x - tr->anchor_min.x) > 1e-4f;
                    const bool stretched_y = std::fabs(tr->anchor_max.y - tr->anchor_min.y) > 1e-4f;
                    const proscenia::Rect nat = compute_rect_scaled(tr, fallback_rect, ui_scale, ui_scale);
                    float pw = 0.0f, ph = 0.0f;
                    if (lg) {
                        std::vector<proscenia::Vec2> c_sizes;
                        for (const auto* ch_tr : tr->children) {
                            if (!ch_tr || !ch_tr->owner_go || !ch_tr->owner_go->active_self ||
                                ch_tr->class_id != 224 ||
                                get_layout_elem(ch_tr->owner_go).ignore_layout) {
                                continue;
                            }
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
                            const float gx = lg->grid_spacing.x * ui_scale;
                            const float gy = lg->grid_spacing.y * ui_scale;
                            const size_t n = c_sizes.size();
                            if (n > 0) {
                                size_t cols = 1;
                                if (lg->constraint == 1 && lg->constraint_count > 0) {
                                    cols = static_cast<size_t>(lg->constraint_count);
                                } else if (lg->constraint == 2 && lg->constraint_count > 0) {
                                    const size_t rows = static_cast<size_t>(lg->constraint_count);
                                    cols = (n + rows - 1u) / rows;
                                } else {
                                    const float avail_w = std::max(cw, fallback_rect.width - pl - pr);
                                    cols = static_cast<size_t>(std::max(
                                        1.0f, std::floor((avail_w + gx) / (cw + gx))));
                                }
                                const size_t rows = (n + cols - 1u) / cols;
                                pw = pl + pr + static_cast<float>(cols) * cw +
                                     static_cast<float>(cols - 1u) * gx;
                                ph = pt + pb + static_cast<float>(rows) * ch +
                                     static_cast<float>(rows - 1u) * gy;
                            } else {
                                pw = pl + pr;
                                ph = pt + pb;
                            }
                        }
                    } else {
                        pw = (!stretched_x && tr->size_delta.x > 1.0f) ? nat.width
                             : (tr->size_delta.x > 1.0f ? tr->size_delta.x * ui_scale : 0.0f);
                        ph = (!stretched_y && tr->size_delta.y > 1.0f) ? nat.height
                             : (tr->size_delta.y > 1.0f ? tr->size_delta.y * ui_scale : 0.0f);
                        float max_cw = 0.0f, max_ch = 0.0f;
                        for (const auto* ch_tr : tr->children) {
                            if (!ch_tr || !ch_tr->owner_go || !ch_tr->owner_go->active_self ||
                                ch_tr->class_id != 224) {
                                continue;
                            }
                            const auto cs = fn(fn, ch_tr->owner_go, fallback_rect, depth + 1);
                            max_cw = std::max(max_cw, cs.x);
                            max_ch = std::max(max_ch, cs.y);
                        }
                        if (pw < 1.0f) pw = max_cw;
                        if (ph < 1.0f) ph = max_ch;
                    }
                    if (le.has_element) {
                        if (le.preferred_width >= 0.0f) pw = le.preferred_width * ui_scale;
                        if (le.preferred_height >= 0.0f) ph = le.preferred_height * ui_scale;
                        if (le.min_width >= 0.0f) pw = std::max(pw, le.min_width * ui_scale);
                        if (le.min_height >= 0.0f) ph = std::max(ph, le.min_height * ui_scale);
                    }
                    const proscenia::Vec2 out{std::max(0.0f, pw), std::max(0.0f, ph)};
                    pref_memo.emplace(go, out);
                    return out;
                };

                struct DeferredOverlayCanvas {
                    const proscenia::NativeAssetObject* go = nullptr;
                    proscenia::Rect rect;
                    int32_t sorting_order = 0;
                    float alpha = 1.0f;
                    bool interact = true;
                    bool blocks = true;
                    float rot = 0.0f;
                    float sx = 1.0f;
                    float sy = 1.0f;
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

                std::function<void(const proscenia::NativeAssetObject*, const proscenia::Rect&,
                                   float, bool, bool, const proscenia::Rect*, float, int, bool,
                                   bool, float, float)>
                    visit_ui;
                visit_ui = [&](const proscenia::NativeAssetObject* go,
                               const proscenia::Rect& parent_rect, float parent_alpha,
                               bool parent_interact, bool parent_blocks,
                               const proscenia::Rect* override_rect, float accum_rot, int depth,
                               bool allow_override_canvas, bool inside_interactive,
                               float parent_sx, float parent_sy) {
                    if (!go || !go->active_self || depth > 24 || !go->transform ||
                        go->transform->class_id != 224) {
                        return;
                    }
                    const auto* tr = go->transform;
                    if (depth > 0 && (std::fabs(tr->local_scale.x) < 1e-4f ||
                                      std::fabs(tr->local_scale.y) < 1e-4f)) {
                        return;
                    }
                    if (depth > 0 && !allow_override_canvas) {
                        for (const auto* c : go->components) {
                            if (c && c->class_id == 223 && c->enabled &&
                                c->canvas_override_sorting) {
                                const proscenia::Rect ov_rect =
                                    override_rect
                                        ? *override_rect
                                        : compute_rect_scaled(tr, parent_rect, parent_sx, parent_sy);
                                deferred_overlays.push_back(DeferredOverlayCanvas{
                                    go, ov_rect, c->canvas_sorting_order, parent_alpha,
                                    parent_interact, parent_blocks, accum_rot, parent_sx,
                                    parent_sy});
                                return;
                            }
                        }
                    }

                    float grp_alpha = parent_alpha;
                    bool eff_interact = parent_interact;
                    bool eff_blocks = parent_blocks;
                    bool has_mask = false;
                    bool show_mask_graphic = true;
                    bool has_rect_mask_2d = false;
                    bool go_has_button = false;
                    bool go_has_canvas = false;
                    const proscenia::LayoutGroupSpec* active_layout = nullptr;
                    int32_t fit_h = 0, fit_v = 0;
                    for (const auto* c : go->components) {
                        if (!c || !c->enabled) continue;
                        if (c->class_id == 223) go_has_canvas = true;
                        if (c->class_id == 225) {
                            grp_alpha = proscenia::combine_canvas_group_alpha(
                                grp_alpha, c->canvas_alpha, c->canvas_ignore_parent_groups);
                            eff_interact = c->canvas_ignore_parent_groups
                                               ? c->canvas_interactable
                                               : (eff_interact && c->canvas_interactable);
                            eff_blocks = c->canvas_ignore_parent_groups
                                             ? c->canvas_blocks_raycasts
                                             : (eff_blocks && c->canvas_blocks_raycasts);
                        }
                        if (c->ui_has_mask) {
                            has_mask = true;
                            show_mask_graphic = show_mask_graphic && c->ui_show_mask_graphic;
                        }
                        if (c->ui_has_rect_mask_2d) has_rect_mask_2d = true;
                        if (c->is_button || c->is_toggle || c->is_dropdown || c->is_slider ||
                            c->is_pointer_handler) {
                            go_has_button = true;
                        }
                        if (c->layout_group.kind != proscenia::LayoutGroupKind::None) {
                            active_layout = &c->layout_group;
                        }
                        if (c->content_fit_h > 0) fit_h = c->content_fit_h;
                        if (c->content_fit_v > 0) fit_v = c->content_fit_v;
                    }
                    const float eff_rot = accum_rot + quat_to_screen_rotation_rad(tr->local_rotation);
                    proscenia::Rect rect = override_rect
                                               ? *override_rect
                                               : compute_rect_scaled(tr, parent_rect, parent_sx,
                                                                     parent_sy);
                    if (fit_h > 0 || fit_v > 0) {
                        const proscenia::Vec2 pref =
                            measure_preferred(measure_preferred, go, rect, depth);
                        if (fit_h > 0 && pref.x > 1.0f) {
                            rect.x += (rect.width - pref.x) * tr->pivot.x;
                            rect.width = pref.x;
                        }
                        if (fit_v > 0 && pref.y > 1.0f) {
                            rect.y += (rect.height - pref.y) * (1.0f - tr->pivot.y);
                            rect.height = pref.y;
                        }
                    }
                    // Apply non-unit localScale around RectTransform.pivot and propagate to children
                    // (matching tools/proscenia_player/main.mm).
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

                    const auto* cr = find_canvas_renderer(go);
                    const bool culled = cr && cr->cr_cull;
                    const float cr_alpha = cr ? std::clamp(cr->cr_alpha, 0.0f, 1.0f) : 1.0f;
                    const proscenia::Rect hit_rect =
                        scissor_stack.empty() ? rect : intersect_rect(scissor_stack.back(), rect);
                    const bool next_inside_interactive = inside_interactive || go_has_button;
                    if (!next_inside_interactive && !culled && cr_alpha > 0.05f &&
                        grp_alpha > 0.05f && eff_blocks && hit_rect.width > 1.0f &&
                        hit_rect.height > 1.0f) {
                        for (const auto* c : go->components) {
                            if (!c || !c->enabled || !c->ui_has_graphic || !c->ui_raycast_target) {
                                continue;
                            }
                            if (has_mask && !show_mask_graphic) continue;
                            const proscenia::Color hit_col =
                                obj_bridge->read_live_ui_color(script_host, *c, false, false);
                            const float cra = cr ? std::clamp(cr->cr_color.a, 0.0f, 1.0f) : 1.0f;
                            if (hit_col.a * cra * cr_alpha * grp_alpha > 0.05f) {
                                ui_hits.push_back(UiHitEntry{nullptr, false, false, 0, hit_rect,
                                                             hit_rect, go->name_utf8});
                                break;
                            }
                        }
                    }

                    for (const auto* c : go->components) {
                        if (!c || !c->enabled) continue;
                        if (c->is_slider && eff_interact && eff_blocks) {
                            proscenia::Rect track = rect;
                            proscenia::Rect s_hit = rect;
                            if (const auto* handle_tr =
                                    obj_bridge->get_slider_handle_transform(script_host, *c)) {
                                const auto* cont = handle_tr->parent;
                                if (cont && cont != tr) {
                                    std::vector<const proscenia::NativeAssetObject*> chain;
                                    const auto* cur = cont;
                                    for (int g = 0; cur && cur != tr && g < 8; ++g) {
                                        chain.push_back(cur);
                                        cur = cur->parent;
                                    }
                                    if (cur == tr) {
                                        proscenia::Rect srect = rect;
                                        float csx = eff_sx, csy = eff_sy;
                                        for (auto ci = chain.rbegin(); ci != chain.rend(); ++ci) {
                                            srect = compute_rect_scaled(*ci, srect, csx, csy);
                                            csx *= std::fabs((*ci)->local_scale.x);
                                            csy *= std::fabs((*ci)->local_scale.y);
                                        }
                                        track = srect;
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
                            if (!scissor_stack.empty()) {
                                s_hit = intersect_rect(scissor_stack.back(), s_hit);
                            }
                            if (s_hit.width > 1.0f && s_hit.height > 1.0f) {
                                const int32_t sdir =
                                    obj_bridge->get_slider_direction(script_host, *c);
                                ui_hits.push_back(UiHitEntry{c, false, true, sdir, s_hit, track,
                                                             go->name_utf8});
                            }
                        } else if ((c->is_button || c->is_toggle || c->is_dropdown) &&
                                   eff_interact && eff_blocks && hit_rect.width > 1.0f &&
                                   hit_rect.height > 1.0f) {
                            ui_hits.push_back(
                                UiHitEntry{c, false, false, 0, hit_rect, hit_rect, go->name_utf8});
                        } else if (c->is_pointer_handler && eff_interact && eff_blocks &&
                                   hit_rect.width > 1.0f && hit_rect.height > 1.0f) {
                            // Unity UGUI GraphicRaycaster skips non-Graphic handlers: Canvas roots
                            // never steal clicks, and background catch-all receivers sit at the
                            // bottom of their Canvas below foreground buttons.
                            if (has_raycast_graphic_for_handler(has_raycast_graphic_for_handler,
                                                                go, 0)) {
                                ui_hits.push_back(UiHitEntry{c, true, false, 0, hit_rect, hit_rect,
                                                             go->name_utf8});
                            } else if (!go_has_canvas) {
                                const auto ins =
                                    ui_hits.begin() +
                                    static_cast<std::ptrdiff_t>(
                                        std::min(canvas_hits_start, ui_hits.size()));
                                ui_hits.insert(ins, UiHitEntry{c, true, false, 0, hit_rect,
                                                               hit_rect, go->name_utf8});
                            }
                        }
                        if (!c->ui_has_graphic || culled) continue;
                        if (has_mask && !show_mask_graphic) continue;
                        proscenia::Color col =
                            obj_bridge->read_live_ui_color(script_host, *c, false, false);
                        if (cr) {
                            col.r *= std::clamp(cr->cr_color.r, 0.0f, 1.0f);
                            col.g *= std::clamp(cr->cr_color.g, 0.0f, 1.0f);
                            col.b *= std::clamp(cr->cr_color.b, 0.0f, 1.0f);
                            col.a *= cr_alpha;
                        }
                        col.a *= grp_alpha;
                        if (col.a <= 0.004f || rect.width <= 0.5f || rect.height <= 0.5f) continue;

                        if (c->ui_is_raw_image) {
                            const auto* tn = obj_bridge->read_live_ui_texture(script_host, *c);
                            if (tn && tn->class_id == 84) {
                                auto rtit = offscreen_rts.find(tn);
                                if (rtit != offscreen_rts.end() &&
                                    rtit->second.handle != proscenia::kNullTextureHandle) {
                                    flush_ui_quads();
                                    const auto uv =
                                        obj_bridge->read_live_ui_uv_rect(script_host, *c);
                                    const float x0 = rect.x;
                                    const float y0 = rect.y;
                                    const float x1 = rect.x + rect.width;
                                    const float y1 = rect.y + rect.height;
                                    const float cx = 0.5f * (x0 + x1);
                                    const float cy = 0.5f * (y0 + y1);
                                    const float cs = std::cos(eff_rot);
                                    const float sn = std::sin(eff_rot);
                                    auto rot = [cx, cy, cs, sn](float px, float py) {
                                        const float dx = px - cx;
                                        const float dy = py - cy;
                                        return std::pair<float, float>{cx + dx * cs - dy * sn,
                                                                       cy + dx * sn + dy * cs};
                                    };
                                    const auto p0 = rot(x0, y0);
                                    const auto p1 = rot(x1, y0);
                                    const auto p2 = rot(x1, y1);
                                    const auto p3 = rot(x0, y1);
                                    // GL FBO row 0 is bottom; flip V when sampling into top-down UI.
                                    const float u0 = uv.x;
                                    const float u1 = uv.x + uv.width;
                                    const float v0 = uv.y + uv.height;
                                    const float v1 = uv.y;
                                    const proscenia::Vertex2D rverts[4]{
                                        {p0.first, p0.second, u0, v0, col},
                                        {p1.first, p1.second, u1, v0, col},
                                        {p2.first, p2.second, u1, v1, col},
                                        {p3.first, p3.second, u0, v1, col},
                                    };
                                    const uint32_t ridx[6]{0u, 1u, 2u, 0u, 2u, 3u};
                                    proscenia::Draw2DOptions ropts{};
                                    ropts.blend = proscenia::BlendMode::Alpha;
                                    ropts.premultiplied_texture = true;
                                    renderer.draw_indexed_triangles_ex(rtit->second.handle, rverts,
                                                                       ridx, ropts);
                                    ++ui_quads_submitted;
                                    drew_any = true;
                                }
                                continue;
                            }
                            const auto* ge = tn ? ensure_gpu_texture_obj(tn) : nullptr;
                            if (ge) {
                                const auto uv = obj_bridge->read_live_ui_uv_rect(script_host, *c);
                                ui_quads.push_back(proscenia::UiQuadItem{
                                    ge->handle, rect, uv, col, 1.0f, eff_rot});
                            } else {
                                ui_quads.push_back(proscenia::UiQuadItem{
                                    proscenia::kNullTextureHandle, rect,
                                    proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f}, col, 1.0f, eff_rot});
                            }
                        } else {
                            const auto* sp = obj_bridge->read_live_ui_sprite(script_host, *c);
                            const GpuTextureEntry* ge = nullptr;
                            if (sp) {
                                ge = ensure_gpu_texture_obj(sp->sprite_texture);
                                if (!ge && !sp->sprite_tex_file_key.empty() &&
                                    sp->sprite_tex_path_id != 0) {
                                    ge = ensure_gpu_texture(sp->sprite_tex_file_key,
                                                            sp->sprite_tex_path_id);
                                }
                            }
                            if (sp && ge) {
                                proscenia::Rect drect = rect;
                                if (c->ui_preserve_aspect && sp->sprite_rect.width > 0.0f &&
                                    sp->sprite_rect.height > 0.0f) {
                                    const float sa = sp->sprite_rect.width / sp->sprite_rect.height;
                                    const float da = drect.width / std::max(1.0f, drect.height);
                                    if (sa > da) {
                                        const float nh = drect.width / sa;
                                        drect.y += (drect.height - nh) * tr->pivot.y;
                                        drect.height = nh;
                                    } else {
                                        const float nw = drect.height * sa;
                                        drect.x += (drect.width - nw) * tr->pivot.x;
                                        drect.width = nw;
                                    }
                                }
                                if (c->ui_image_type == 1) {
                                    proscenia::append_nine_slice_quads(
                                        ui_quads, ge->handle, drect, sp->sprite_rect,
                                        sp->sprite_border, ge->width, ge->height, ui_scale, col,
                                        1.0f, eff_rot);
                                } else {
                                    proscenia::Rect uv = proscenia::sprite_rect_to_top_down_uv(
                                        sp->sprite_rect, ge->width, ge->height);
                                    if (c->ui_image_type == 3) {
                                        const float f = std::clamp(c->ui_fill_amount, 0.0f, 1.0f);
                                        if (f <= 0.001f) continue;
                                        drect.width *= f;
                                        uv.width *= f;
                                    }
                                    ui_quads.push_back(proscenia::UiQuadItem{
                                        ge->handle, drect, uv, col, 1.0f, eff_rot});
                                }
                            } else {
                                ui_quads.push_back(proscenia::UiQuadItem{
                                    proscenia::kNullTextureHandle, rect,
                                    proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f}, col, 1.0f, eff_rot});
                            }
                        }
                    }

                    for (const auto* c : go->components) {
                        if (!c || !c->enabled || !c->ui_has_text || culled || cr_alpha <= 0.01f ||
                            rect.width < 8.0f || rect.height < 8.0f) {
                            continue;
                        }
                        const bool is_tmp =
                            c->ui_is_tmp ||
                            c->script_full_name.find("TMP") != std::string::npos ||
                            c->script_full_name.find("TMPro") != std::string::npos ||
                            c->script_full_name.find("TextMeshPro") != std::string::npos;
                        const proscenia::Color live_tc =
                            obj_bridge->read_live_ui_color(script_host, *c, true, is_tmp);
                        proscenia::Color draw_tc{live_tc.r, live_tc.g, live_tc.b,
                                                 live_tc.a * grp_alpha * cr_alpha};
                        if (cr) {
                            draw_tc.r *= std::clamp(cr->cr_color.r, 0.0f, 1.0f);
                            draw_tc.g *= std::clamp(cr->cr_color.g, 0.0f, 1.0f);
                            draw_tc.b *= std::clamp(cr->cr_color.b, 0.0f, 1.0f);
                            draw_tc.a *= std::clamp(cr->cr_color.a, 0.0f, 1.0f);
                        }
                        if (draw_tc.a <= 0.01f) continue;
                        const std::string live_txt =
                            obj_bridge->read_live_ui_text(script_host, *c);
                        if (live_txt.empty()) continue;
                        const float live_fs =
                            obj_bridge->read_live_ui_font_size(script_host, *c);
                        const int32_t live_al =
                            obj_bridge->read_live_ui_alignment(script_host, *c);
                        const float px = std::clamp(
                            live_fs * ui_scale, 10.0f, std::max(14.0f, rect.height * 0.85f));
                        const UiTextAlign align = map_text_alignment_full(live_al, is_tmp);
                        const auto* font_nat = obj_bridge->read_live_ui_font(script_host, *c);
                        if (const auto* te = get_or_create_text_tex(
                                live_txt, px, static_cast<uint32_t>(rect.width),
                                static_cast<uint32_t>(rect.height), align.horiz, font_nat)) {
                            float tw = static_cast<float>(te->width);
                            float th = static_cast<float>(te->height);
                            if (tw > rect.width || th > rect.height) {
                                const float s = std::min(rect.width / std::max(1.0f, tw),
                                                         rect.height / std::max(1.0f, th));
                                tw *= s;
                                th *= s;
                            }
                            float tx = rect.x + (rect.width - tw) * 0.5f;
                            if (align.horiz == 0) tx = rect.x;
                            else if (align.horiz == 2) tx = rect.x + rect.width - tw;
                            float ty = rect.y + (rect.height - th) * 0.5f;
                            if (align.vert == 0) ty = rect.y;
                            else if (align.vert == 2) ty = rect.y + rect.height - th;
                            ui_quads.push_back(proscenia::UiQuadItem{
                                te->handle, proscenia::Rect{tx, ty, tw, th},
                                proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f}, draw_tc, 1.0f, eff_rot});
                            ++txt_quads_last;
                        }
                    }

                    const bool push_scissor =
                        (has_mask || has_rect_mask_2d) && rect.width > 0.5f && rect.height > 0.5f;
                    if (push_scissor) {
                        flush_ui_quads();
                        const proscenia::Rect clip = scissor_stack.empty()
                                                         ? rect
                                                         : intersect_rect(scissor_stack.back(), rect);
                        scissor_stack.push_back(clip);
                        renderer.set_scissor_rect(&scissor_stack.back());
                    }

                    if (active_layout) {
                        std::vector<const proscenia::NativeAssetObject*> free_children;
                        std::vector<const proscenia::NativeAssetObject*> layout_children;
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
                            const proscenia::Rect nat_r =
                                compute_rect_scaled(ch_tr, rect, eff_sx, eff_sy);
                            const proscenia::Vec2 pref =
                                measure_preferred(measure_preferred, ch_tr->owner_go, rect,
                                                  depth + 1);
                            const float cw = (active_layout->control_width || nat_r.width < 1.0f)
                                                 ? pref.x
                                                 : nat_r.width;
                            const float ch = (active_layout->control_height || nat_r.height < 1.0f)
                                                 ? pref.y
                                                 : nat_r.height;
                            child_sizes.push_back(
                                proscenia::Vec2{std::max(1.0f, cw), std::max(1.0f, ch)});
                            child_flex.push_back(proscenia::Vec2{
                                (le.has_element && le.flexible_width > 0.0f) ? le.flexible_width
                                                                             : 0.0f,
                                (le.has_element && le.flexible_height > 0.0f) ? le.flexible_height
                                                                              : 0.0f});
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
                            visit_ui(fgo, rect, grp_alpha, eff_interact, eff_blocks, nullptr,
                                     eff_rot, depth + 1, false, next_inside_interactive, eff_sx,
                                     eff_sy);
                        }
                        for (size_t ci = 0; ci < layout_children.size(); ++ci) {
                            visit_ui(layout_children[ci], rect, grp_alpha, eff_interact, eff_blocks,
                                     &solved[ci], eff_rot, depth + 1, false,
                                     next_inside_interactive, eff_sx, eff_sy);
                        }
                    } else {
                        for (const auto* ch_tr : tr->children) {
                            if (ch_tr && ch_tr->owner_go) {
                                visit_ui(ch_tr->owner_go, rect, grp_alpha, eff_interact, eff_blocks,
                                         nullptr, eff_rot, depth + 1, false,
                                         next_inside_interactive, eff_sx, eff_sy);
                            }
                        }
                    }

                    if (push_scissor) {
                        flush_ui_quads();
                        scissor_stack.pop_back();
                        renderer.set_scissor_rect(
                            scissor_stack.empty() ? nullptr : &scissor_stack.back());
                    }
                };

                const proscenia::Rect root_rect{0.0f, 0.0f, vw, vh};
                size_t next_world_mesh = 0;
                for (const auto& rc : root_canvases) {
                    while (next_world_mesh < world_meshes.size()) {
                        const auto& wm = world_meshes[next_world_mesh];
                        if (wm.cam.cam && wm.cam.cam->cam_target_texture &&
                            wm.cam.cam->cam_target_texture->class_id == 84) {
                            ++next_world_mesh;
                            continue;
                        }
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
                    // Look up CanvasScaler (MonoBehaviour cid=114), NOT Canvas (cid=223).
                    ui_scale = vh / 1080.0f;
                    for (const auto* c : rc.go->components) {
                        if (c && c->class_id == 114 && c->enabled && c->canvas_scale_mode == 1 &&
                            c->canvas_ref_resolution.x > 1.0f &&
                            c->canvas_ref_resolution.y > 1.0f) {
                            const float log_w = std::log2(vw / c->canvas_ref_resolution.x);
                            const float log_h = std::log2(vh / c->canvas_ref_resolution.y);
                            const float m = c->canvas_match_wh;
                            ui_scale = std::pow(2.0f, log_w * (1.0f - m) + log_h * m);
                            break;
                        }
                    }
                    ui_scale = std::max(0.1f, ui_scale);
                    pref_memo.clear();
                    canvas_hits_start = ui_hits.size();
                    visit_ui(rc.go, root_rect, rc.anc_alpha, rc.anc_interact, rc.anc_blocks,
                             &root_rect, 0.0f, 0, true, false, ui_scale, ui_scale);
                }
                while (next_world_mesh < world_meshes.size()) {
                    const auto& wm = world_meshes[next_world_mesh];
                    if (wm.cam.cam && wm.cam.cam->cam_target_texture &&
                        wm.cam.cam->cam_target_texture->class_id == 84) {
                        ++next_world_mesh;
                        continue;
                    }
                    flush_ui_quads();
                    draw_world_mesh(wm);
                    ++next_world_mesh;
                }
                if (!deferred_overlays.empty()) {
                    std::stable_sort(deferred_overlays.begin(), deferred_overlays.end(),
                                     [](const DeferredOverlayCanvas& a,
                                        const DeferredOverlayCanvas& b) {
                                         return a.sorting_order < b.sorting_order;
                                     });
                    for (const auto& ov : deferred_overlays) {
                        ui_scale = ov.sx;
                        pref_memo.clear();
                        canvas_hits_start = ui_hits.size();
                        visit_ui(ov.go, ov.rect, ov.alpha, ov.interact, ov.blocks, &ov.rect, ov.rot,
                                 1, true, false, ov.sx, ov.sy);
                    }
                }
                flush_ui_quads();
                ui_quads_last = ui_quads_submitted;
                }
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
    if (game_booted && obj_bridge && script_host) {
        obj_bridge->invoke_application_quit(script_host);
    }
#if defined(PROSCENIA_HAS_GLES)
    if (render_ready) {
        for (const auto& [_, entry] : gpu_textures) {
            renderer.destroy_texture(entry.handle);
        }
        gpu_textures.clear();
        for (const auto& [_, entry] : text_textures) {
            renderer.destroy_texture(entry.handle);
        }
        text_textures.clear();
        for (auto h : mask_rt_pool) {
            if (h != proscenia::kNullTextureHandle) renderer.destroy_texture(h);
        }
        mask_rt_pool.clear();
        mask_rt_sizes.clear();
        for (const auto& [_, entry] : offscreen_rts) {
            if (entry.handle != proscenia::kNullTextureHandle) {
                renderer.destroy_texture(entry.handle);
            }
        }
        offscreen_rts.clear();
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
            g_decode_mid =
                env->GetStaticMethodID(g_activity_cls, "decodeImageRgba", "([B[IZ)[B");
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                g_decode_mid = nullptr;
            }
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
