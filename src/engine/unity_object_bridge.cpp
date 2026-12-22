#include "proscenia/engine/unity_object_bridge.hpp"

#include "proscenia/assets/asset_bundle.hpp"
#include "proscenia/assets/binary_reader.hpp"
#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/core/log.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace proscenia {

namespace {

// Public Unity 6000.x blittable interop struct layouts:
//  ManagedSpanWrapper:    { void* begin; int32_t length; }
//  BlittableArrayWrapper: { void* data;  int32_t size; int32_t updateFlags; }
struct ManagedSpanWrapper {
    const void* begin = nullptr;
    int32_t length = 0;
};

struct BlittableArrayWrapper {
    void* data = nullptr;
    int32_t size = 0;
    int32_t update_flags = 0;
};

bool is_scene_file_key(std::string_view key) {
    if (key.size() < 6u || !key.starts_with("level")) return false;
    for (size_t i = 5u; i < key.size(); ++i) {
        if (key[i] < '0' || key[i] > '9') return false;
    }
    return true;
}

bool is_go_hierarchy_active(const NativeAssetObject* go) {
    if (!go || !go->active_self) return false;
    const NativeAssetObject* tr = go->transform;
    int depth = 0;
    while (tr && tr->parent && depth++ < 64) {
        tr = tr->parent;
        if (tr->owner_go && !tr->owner_go->active_self) return false;
    }
    return true;
}

void mark_hierarchy_prefab(NativeAssetObject* node, bool is_template,
                           std::unordered_set<NativeAssetObject*>& visited) {
    if (!node || !visited.insert(node).second) return;
    NativeAssetObject* go = (node->class_id == 1) ? node : node->owner_go;
    if (!go) {
        node->is_prefab_template = is_template;
        return;
    }
    if (!visited.insert(go).second && node != go) return;
    go->is_prefab_template = is_template;
    for (auto* c : go->components) {
        if (c) c->is_prefab_template = is_template;
    }
    if (go->transform) {
        go->transform->is_prefab_template = is_template;
        for (auto* ch_tr : go->transform->children) {
            if (ch_tr && ch_tr->owner_go) {
                mark_hierarchy_prefab(ch_tr->owner_go, is_template, visited);
            }
        }
    }
}

void mark_hierarchy_prefab(NativeAssetObject* node, bool is_template) {
    std::unordered_set<NativeAssetObject*> visited;
    mark_hierarchy_prefab(node, is_template, visited);
}

void append_codepoint_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

std::string read_managed_string_utf8(proscenia_script_host_t* host, proscenia_vm_object_t str_obj,
                                     size_t max_chars = 512u) {
    if (!host || !host->vtable || str_obj == PROSCENIA_VM_HANDLE_NULL ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return {};
    }
    proscenia_vm_class_t str_c = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_method_t m_len = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_method_t m_ch = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->get_object_class(host, str_obj, &str_c) != PROSCENIA_SCRIPT_OK ||
        host->vtable->find_method(host, str_c, "get_Length", 0u, &m_len) != PROSCENIA_SCRIPT_OK ||
        host->vtable->find_method(host, str_c, "get_Chars", 1u, &m_ch) != PROSCENIA_SCRIPT_OK) {
        return {};
    }
    char ebuf[128] = {};
    proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
    proscenia_value_t lv{};
    if (host->vtable->invoke_method(host, m_len, str_obj, 0u, nullptr, &lv, &eb) !=
            PROSCENIA_SCRIPT_OK ||
        lv.as.i32 <= 0) {
        return {};
    }
    const size_t n = std::min(static_cast<size_t>(lv.as.i32), max_chars);
    std::string out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        proscenia_value_t idx{};
        idx.kind = PROSCENIA_VAL_I32;
        idx.as.i32 = static_cast<int32_t>(i);
        proscenia_value_t cv{};
        if (host->vtable->invoke_method(host, m_ch, str_obj, 1u, &idx, &cv, &eb) !=
            PROSCENIA_SCRIPT_OK) {
            break;
        }
        const uint32_t ch = static_cast<uint32_t>(cv.as.i32) & 0xFFFFu;
        if (ch >= 0xD800u && ch <= 0xDBFFu && i + 1u < n) {
            proscenia_value_t idx2{};
            idx2.kind = PROSCENIA_VAL_I32;
            idx2.as.i32 = static_cast<int32_t>(i + 1u);
            proscenia_value_t cv2{};
            if (host->vtable->invoke_method(host, m_ch, str_obj, 1u, &idx2, &cv2, &eb) ==
                PROSCENIA_SCRIPT_OK) {
                const uint32_t lo = static_cast<uint32_t>(cv2.as.i32) & 0xFFFFu;
                if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                    const uint32_t cp =
                        0x10000u + (((ch - 0xD800u) << 10u) | (lo - 0xDC00u));
                    append_codepoint_utf8(out, cp);
                    ++i;
                    continue;
                }
            }
        }
        append_codepoint_utf8(out, ch);
    }
    return out;
}

struct NativeAnimCurve {
    struct Key {
        float time = 0.0f;
        float value = 0.0f;
        float in_tan = 0.0f;
        float out_tan = 0.0f;
        int32_t tangent_mode = 0;
        int32_t weighted_mode = 0;
        float in_weight = 0.0f;
        float out_weight = 0.0f;
    };
    std::vector<Key> keys;
    int32_t pre_wrap = 0;
    int32_t post_wrap = 0;
    int32_t rotation_order = 4;
};

static float wrap_curve_time(float t, float t0, float t1, int32_t mode) {
    const float span = t1 - t0;
    if (span <= 1e-6f) return t0;
    if (mode == 2) { // WrapMode.Loop
        float x = std::fmod(t - t0, span);
        if (x < 0.0f) x += span;
        return t0 + x;
    }
    if (mode == 4) { // WrapMode.PingPong
        const float period = span * 2.0f;
        float x = std::fmod(t - t0, period);
        if (x < 0.0f) x += period;
        return (x <= span) ? (t0 + x) : (t1 - (x - span));
    }
    return std::clamp(t, t0, t1);
}

static float eval_anim_curve(const NativeAnimCurve& c, float t) {
    if (c.keys.empty()) return 0.0f;
    if (c.keys.size() == 1u) return c.keys.front().value;
    const float t0 = c.keys.front().time;
    const float t1 = c.keys.back().time;
    if (t < t0) {
        if (c.pre_wrap == 2 || c.pre_wrap == 4) {
            t = wrap_curve_time(t, t0, t1, c.pre_wrap);
        } else {
            return c.keys.front().value;
        }
    } else if (t > t1) {
        if (c.post_wrap == 2 || c.post_wrap == 4) {
            t = wrap_curve_time(t, t0, t1, c.post_wrap);
        } else {
            return c.keys.back().value;
        }
    }
    if (t <= t0) return c.keys.front().value;
    if (t >= t1) return c.keys.back().value;
    auto it = std::lower_bound(
        c.keys.begin(), c.keys.end(), t,
        [](const NativeAnimCurve::Key& a, float x) { return a.time < x; });
    if (it == c.keys.begin()) return it->value;
    if (it == c.keys.end()) return c.keys.back().value;
    const auto& k1 = *it;
    const auto& k0 = *(it - 1);
    const float dt = k1.time - k0.time;
    const float u = (dt > 1e-6f) ? ((t - k0.time) / dt) : 0.0f;
    const float u2 = u * u;
    const float u3 = u2 * u;
    return (2.0f * u3 - 3.0f * u2 + 1.0f) * k0.value +
           (u3 - 2.0f * u2 + u) * (k0.out_tan * dt) +
           (-2.0f * u3 + 3.0f * u2) * k1.value +
           (u3 - u2) * (k1.in_tan * dt);
}

// Unity 2018.1+ binary Keyframe layout omits editor tangentMode (7 x 4B = 28B/key),
// followed by m_PreInfinity, m_PostInfinity, and m_RotationOrder (3 x int32).
static bool read_animation_curve_binary(BinaryReader& r, NativeAnimCurve& out,
                                        std::string& stop_reason) {
    auto cnt_r = r.read_u32();
    if (!cnt_r || cnt_r.value() > 100000u ||
        static_cast<size_t>(cnt_r.value()) * 28u + 12u > r.remaining()) {
        stop_reason = "bad_anim_curve";
        return false;
    }
    const uint32_t kcnt = cnt_r.value();
    out.keys.clear();
    out.keys.reserve(kcnt);
    for (uint32_t ki = 0; ki < kcnt; ++ki) {
        auto tm = r.read_f32();
        auto val = r.read_f32();
        auto in_s = r.read_f32();
        auto out_s = r.read_f32();
        auto wm = r.read_i32();
        auto iw = r.read_f32();
        auto ow = r.read_f32();
        if (!tm || !val || !in_s || !out_s || !wm || !iw || !ow) {
            stop_reason = "eof_anim_curve_key";
            return false;
        }
        NativeAnimCurve::Key k{};
        k.time = tm.value();
        k.value = val.value();
        k.in_tan = in_s.value();
        k.out_tan = out_s.value();
        k.tangent_mode = 0;
        k.weighted_mode = wm.value();
        k.in_weight = iw.value();
        k.out_weight = ow.value();
        out.keys.push_back(k);
    }
    auto pre = r.read_i32();
    auto post = r.read_i32();
    auto rot = r.read_i32();
    if (!pre || !post || !rot) {
        stop_reason = "eof_anim_curve_wrap";
        return false;
    }
    out.pre_wrap = pre.value();
    out.post_wrap = post.value();
    out.rotation_order = rot.value();
    return true;
}

static bool populate_managed_anim_curve(proscenia_script_host_t* host, proscenia_vm_object_t obj,
                                        NativeAnimCurve&& parsed) {
    if (!host || !host->vtable || obj == PROSCENIA_VM_HANDLE_NULL) return false;
    void* ptr = nullptr;
    if (host->vtable->get_field_ptr &&
        host->vtable->get_field_ptr(host, obj, "m_Ptr", &ptr) == PROSCENIA_SCRIPT_OK && ptr) {
        *static_cast<NativeAnimCurve*>(ptr) = std::move(parsed);
        return true;
    }
    auto* curve = new NativeAnimCurve(std::move(parsed));
    if (host->vtable->set_field_ptr &&
        host->vtable->set_field_ptr(host, obj, "m_Ptr", curve) == PROSCENIA_SCRIPT_OK) {
        return true;
    }
    delete curve;
    return false;
}

static uint32_t unity_string_to_hash(std::string_view s) {
    // Public Unity Animator.StringToHash matches CRC-32 (IEEE 802.3 polynomial 0xEDB88320).
    uint32_t crc = 0xFFFFFFFFu;
    for (char ch : s) {
        crc ^= static_cast<uint32_t>(static_cast<unsigned char>(ch));
        for (int b = 0; b < 8; ++b) {
            const uint32_t mask = static_cast<uint32_t>(-static_cast<int32_t>(crc & 1u));
            crc = (crc >> 1u) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

void* extract_native_ptr(proscenia_script_host_t* h, const proscenia_value_t& v) {
    if (v.kind == PROSCENIA_VAL_PTR) return v.as.ptr;
    if (v.kind == PROSCENIA_VAL_OBJECT && v.as.obj != PROSCENIA_VM_HANDLE_NULL && h && h->vtable &&
        h->vtable->get_field_ptr) {
        void* cached = nullptr;
        (void)h->vtable->get_field_ptr(h, v.as.obj, "m_CachedPtr", &cached);
        return cached;
    }
    return nullptr;
}

std::string utf16_to_utf8_basic_str(const std::u16string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        uint32_t cp = s[i];
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < s.size() && s[i + 1] >= 0xDC00u &&
            s[i + 1] <= 0xDFFFu) {
            cp = 0x10000u +
                 (((cp - 0xD800u) << 10) | (static_cast<uint32_t>(s[i + 1]) - 0xDC00u));
            ++i;
        }
        if (cp < 0x80u) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800u) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp < 0x10000u) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    return out;
}

proscenia_script_status_t return_managed_u16_str(proscenia_script_host_t* h, const std::u16string& s16,
                                              proscenia_value_t* out_res,
                                              proscenia_error_buf_t* out_err) {
    if (!out_res) return PROSCENIA_SCRIPT_OK;
    out_res->kind = PROSCENIA_VAL_OBJECT;
    out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
    if (!h || !h->vtable || !h->vtable->create_string) return PROSCENIA_SCRIPT_OK;
    const std::string u8 = utf16_to_utf8_basic_str(s16);
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    if (h->vtable->create_string(h, {u8.data(), u8.size()}, &obj, out_err) == PROSCENIA_SCRIPT_OK) {
        out_res->as.obj = obj;
    }
    return PROSCENIA_SCRIPT_OK;
}

std::u16string utf8_to_utf16_basic(std::string_view s) {
    std::u16string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const uint8_t b0 = static_cast<uint8_t>(s[i]);
        if (b0 < 0x80u) {
            out.push_back(static_cast<char16_t>(b0));
            ++i;
        } else if ((b0 & 0xE0u) == 0xC0u && i + 1u < s.size()) {
            const uint32_t cp = ((b0 & 0x1Fu) << 6u) | (static_cast<uint8_t>(s[i + 1u]) & 0x3Fu);
            out.push_back(static_cast<char16_t>(cp));
            i += 2u;
        } else if ((b0 & 0xF0u) == 0xE0u && i + 2u < s.size()) {
            const uint32_t cp = ((b0 & 0x0Fu) << 12u) |
                                ((static_cast<uint8_t>(s[i + 1u]) & 0x3Fu) << 6u) |
                                (static_cast<uint8_t>(s[i + 2u]) & 0x3Fu);
            out.push_back(static_cast<char16_t>(cp));
            i += 3u;
        } else if ((b0 & 0xF8u) == 0xF0u && i + 3u < s.size()) {
            uint32_t cp = ((b0 & 0x07u) << 18u) |
                          ((static_cast<uint8_t>(s[i + 1u]) & 0x3Fu) << 12u) |
                          ((static_cast<uint8_t>(s[i + 2u]) & 0x3Fu) << 6u) |
                          (static_cast<uint8_t>(s[i + 3u]) & 0x3Fu);
            cp -= 0x10000u;
            out.push_back(static_cast<char16_t>(0xD800u + (cp >> 10u)));
            out.push_back(static_cast<char16_t>(0xDC00u + (cp & 0x3FFu)));
            i += 4u;
        } else {
            out.push_back(u'?');
            ++i;
        }
    }
    return out;
}

// Minimal recursive-descent JSON field populator for UnityEngine.JsonUtility::FromJsonInternal.
// Populates string, string[], bool, integer, and float fields directly through the pure C11 ABI.
class SimpleJsonPopulator {
public:
    SimpleJsonPopulator(std::string_view src, proscenia_script_host_t* host, proscenia_vm_object_t target)
        : src_(src), host_(host), target_(target) {
        // Skip optional UTF-8 BOM.
        if (src_.size() >= 3u && static_cast<uint8_t>(src_[0]) == 0xEFu &&
            static_cast<uint8_t>(src_[1]) == 0xBBu && static_cast<uint8_t>(src_[2]) == 0xBFu) {
            pos_ = 3u;
        }
        if (host_ && host_->vtable && host_->vtable->get_object_class &&
            host_->vtable->get_serializable_fields && host_->vtable->set_field_data &&
            target_ != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            if (host_->vtable->get_object_class(host_, target_, &cls) == PROSCENIA_SCRIPT_OK &&
                cls != PROSCENIA_VM_HANDLE_NULL) {
                size_t need = 0;
                if (host_->vtable->get_serializable_fields(host_, cls, nullptr, 0, &need) ==
                        PROSCENIA_SCRIPT_OK &&
                    need > 0) {
                    fields_.resize(need);
                    (void)host_->vtable->get_serializable_fields(host_, cls, fields_.data(), need,
                                                                 &need);
                }
            }
        }
    }

    bool populate_object(proscenia_error_buf_t* out_err) {
        skip_ws();
        if (!consume('{')) return false;
        skip_ws();
        if (peek() == '}') {
            ++pos_;
            return true;
        }
        while (pos_ < src_.size()) {
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (!consume(':')) return false;
            skip_ws();
            const char c = peek();
            const proscenia_field_desc_t* fd = find_field(key);
            if (c == '[') {
                std::vector<std::string> items;
                if (!parse_string_array(items)) return false;
                if (host_->vtable->create_string_array && host_->vtable->set_field_object) {
                    std::vector<proscenia_utf8_view_t> views;
                    views.reserve(items.size());
                    for (const auto& s : items) {
                        views.push_back({s.data(), s.size()});
                    }
                    proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
                    if (host_->vtable->create_string_array(host_, views.data(), views.size(), &arr,
                                                           out_err) == PROSCENIA_SCRIPT_OK) {
                        (void)host_->vtable->set_field_object(host_, target_, key.c_str(), arr);
                    }
                }
            } else if (c == '"') {
                std::string val;
                if (!parse_string(val)) return false;
                if (fd && fd->kind == PROSCENIA_FIELD_STRING && host_->vtable->set_field_data) {
                    proscenia_utf8_view_t uv{val.data(), val.size()};
                    (void)host_->vtable->set_field_data(host_, target_, fd->field_id, fd->kind, &uv,
                                                        sizeof(uv));
                }
            } else if (c == 't' || c == 'f') {
                std::string tok;
                if (!parse_literal(tok)) return false;
                if (fd && fd->kind == PROSCENIA_FIELD_BOOL && host_->vtable->set_field_data) {
                    uint8_t b = (tok == "true") ? 1u : 0u;
                    (void)host_->vtable->set_field_data(host_, target_, fd->field_id, fd->kind, &b,
                                                        sizeof(b));
                }
            } else if (c == '-' || (c >= '0' && c <= '9')) {
                std::string tok;
                if (!parse_literal(tok)) return false;
                if (fd && host_->vtable->set_field_data) {
                    if (fd->kind == PROSCENIA_FIELD_F32) {
                        float v = std::strtof(tok.c_str(), nullptr);
                        (void)host_->vtable->set_field_data(host_, target_, fd->field_id, fd->kind,
                                                            &v, sizeof(v));
                    } else if (fd->kind == PROSCENIA_FIELD_F64) {
                        double v = std::strtod(tok.c_str(), nullptr);
                        (void)host_->vtable->set_field_data(host_, target_, fd->field_id, fd->kind,
                                                            &v, sizeof(v));
                    } else if (fd->kind == PROSCENIA_FIELD_I32 || fd->kind == PROSCENIA_FIELD_U32 ||
                               fd->kind == PROSCENIA_FIELD_I64 || fd->kind == PROSCENIA_FIELD_U64 ||
                               fd->kind == PROSCENIA_FIELD_I16 || fd->kind == PROSCENIA_FIELD_U16 ||
                               fd->kind == PROSCENIA_FIELD_I8 || fd->kind == PROSCENIA_FIELD_U8) {
                        int64_t v = std::strtoll(tok.c_str(), nullptr, 10);
                        const size_t sz = (fd->scalar_size == 1 || fd->scalar_size == 2 ||
                                           fd->scalar_size == 4 || fd->scalar_size == 8)
                                              ? fd->scalar_size
                                              : 4u;
                        (void)host_->vtable->set_field_data(host_, target_, fd->field_id, fd->kind,
                                                            &v, sz);
                    }
                }
            } else {
                if (!skip_value()) return false;
            }
            skip_ws();
            if (consume(',')) {
                skip_ws();
                continue;
            }
            return consume('}');
        }
        return false;
    }

private:
    const proscenia_field_desc_t* find_field(const std::string& name) const noexcept {
        for (const auto& f : fields_) {
            if (f.name && name == f.name) return &f;
        }
        return nullptr;
    }

    bool parse_literal(std::string& out) {
        out.clear();
        while (pos_ < src_.size()) {
            const char ch = src_[pos_];
            if (ch == ',' || ch == '}' || ch == ']' || ch == ' ' || ch == '\t' || ch == '\r' ||
                ch == '\n') {
                return !out.empty();
            }
            out.push_back(ch);
            ++pos_;
        }
        return !out.empty();
    }
    void skip_ws() noexcept {
        while (pos_ < src_.size()) {
            const unsigned char c = static_cast<unsigned char>(src_[pos_]);
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
            else break;
        }
    }

    char peek() const noexcept { return pos_ < src_.size() ? src_[pos_] : '\0'; }

    bool consume(char ch) noexcept {
        if (peek() == ch) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool parse_string(std::string& out) {
        skip_ws();
        if (!consume('"')) return false;
        out.clear();
        while (pos_ < src_.size()) {
            const char c = src_[pos_++];
            if (c == '"') return true;
            if (c == '\\' && pos_ < src_.size()) {
                const char esc = src_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u':
                        if (pos_ + 4u <= src_.size()) {
                            unsigned int cp = 0;
                            for (int i = 0; i < 4; ++i) {
                                const char h = src_[pos_++];
                                cp <<= 4u;
                                if (h >= '0' && h <= '9') cp |= static_cast<unsigned int>(h - '0');
                                else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned int>(h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned int>(h - 'A' + 10);
                            }
                            if (cp < 0x80u) {
                                out.push_back(static_cast<char>(cp));
                            } else if (cp < 0x800u) {
                                out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
                                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                            } else {
                                out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
                                out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
                                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                            }
                        }
                        break;
                    default: out.push_back(esc); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parse_string_array(std::vector<std::string>& out) {
        if (!consume('[')) return false;
        skip_ws();
        if (consume(']')) return true;
        while (pos_ < src_.size()) {
            skip_ws();
            if (peek() != '"') {
                if (!skip_value()) return false;
            } else {
                std::string s;
                if (!parse_string(s)) return false;
                out.push_back(std::move(s));
            }
            skip_ws();
            if (consume(',')) continue;
            return consume(']');
        }
        return false;
    }

    bool skip_value() {
        skip_ws();
        const char c = peek();
        if (c == '"') {
            std::string dummy;
            return parse_string(dummy);
        }
        if (c == '{') {
            ++pos_;
            skip_ws();
            if (consume('}')) return true;
            while (pos_ < src_.size()) {
                std::string k;
                if (!parse_string(k)) return false;
                skip_ws();
                if (!consume(':')) return false;
                if (!skip_value()) return false;
                skip_ws();
                if (consume(',')) continue;
                return consume('}');
            }
            return false;
        }
        if (c == '[') {
            ++pos_;
            skip_ws();
            if (consume(']')) return true;
            while (pos_ < src_.size()) {
                if (!skip_value()) return false;
                skip_ws();
                if (consume(',')) continue;
                return consume(']');
            }
            return false;
        }
        while (pos_ < src_.size()) {
            const char ch = src_[pos_];
            if (ch == ',' || ch == '}' || ch == ']' || ch == ' ' || ch == '\t' || ch == '\r' ||
                ch == '\n') {
                return true;
            }
            ++pos_;
        }
        return true;
    }

    std::string_view src_;
    proscenia_script_host_t* host_ = nullptr;
    proscenia_vm_object_t target_ = PROSCENIA_VM_HANDLE_NULL;
    std::vector<proscenia_field_desc_t> fields_;
    size_t pos_ = 0;
};

} // namespace

UnityObjectBridge::~UnityObjectBridge() {
    objects_.clear();
    by_ptr_.clear();
    by_resource_key_.clear();
    by_asset_key_.clear();
    assemblies_.clear();
    classes_.clear();
}

const NativeAssetObject* UnityObjectBridge::find_native(const void* cached_ptr) const noexcept {
    if (!cached_ptr) return nullptr;
    auto it = by_ptr_.find(cached_ptr);
    return it != by_ptr_.end() ? it->second : nullptr;
}

NativeAssetObject* UnityObjectBridge::find_native_mut(const void* cached_ptr) noexcept {
    if (!cached_ptr) return nullptr;
    auto it = by_ptr_.find(cached_ptr);
    return it != by_ptr_.end() ? it->second : nullptr;
}

const NativeAssetObject* UnityObjectBridge::find_go_by_name(std::string_view name) const noexcept {
    for (const auto& up : objects_) {
        if (up && up->class_id == 1 && up->name_utf8 == name) {
            return up.get();
        }
    }
    return nullptr;
}

void UnityObjectBridge::release_all(proscenia_script_host_t* host) {
    if (host && host->vtable && host->vtable->release_handle) {
        for (auto& co : coroutines_) {
            release_coroutine_handles(host, co);
        }
        for (auto& op : pending_async_ops_) {
            if (op.op_gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                host->vtable->release_handle(host, op.op_gc_handle);
            }
        }
        for (auto& plc : player_loop_callbacks_) {
            if (plc.delegate_gc != PROSCENIA_VM_HANDLE_NULL) {
                host->vtable->release_handle(host, plc.delegate_gc);
            }
        }
        for (auto& obj : objects_) {
            if (obj->audio_pcm_buf_gc != PROSCENIA_VM_HANDLE_NULL) {
                host->vtable->release_handle(host, obj->audio_pcm_buf_gc);
                obj->audio_pcm_buf_gc = PROSCENIA_VM_HANDLE_NULL;
                obj->audio_pcm_buf_len = 0;
            }
            if (obj->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                host->vtable->release_handle(host, obj->gc_handle);
                obj->gc_handle = PROSCENIA_VM_HANDLE_NULL;
            }
        }
    }
    player_loop_callbacks_.clear();
    anim_clips_.clear();
    anim_controllers_.clear();
    animators_.clear();
    coroutines_.clear();
    pending_async_ops_.clear();
    pending_video_events_.clear();
    meshes_.clear();
    renderer_mpbs_.clear();
    by_resource_key_.clear();
    by_asset_key_.clear();
    by_ptr_.clear();
    assemblies_.clear();
    classes_.clear();
    objects_.clear();
}

size_t UnityObjectBridge::materialize_scene(proscenia_script_host_t* host,
                                            const std::string& scene_file_name) {
    if (!host || !assets_ || scene_file_name.empty()) return 0u;
    auto sf_r = assets_->load_file(scene_file_name);
    if (!sf_r) return 0u;
    const auto* sf = sf_r.value();
    size_t count = 0u;
    char err_buf[256] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    for (const auto& obj : sf->file.objects) {
        if (obj.class_id != 1) continue;
        auto pl_r = sf->file.object_payload(sf->raw_bytes, obj);
        if (!pl_r) continue;
        ResolvedAssetRef ref{sf, &obj, pl_r.value()};
        if (auto mat = materialize_object(host, ref, &err, 0); mat && mat.value()) {
            ++count;
        }
    }
    return count;
}

const NativeAssetObject* UnityObjectBridge::find_relative_transform(
    const NativeAssetObject* base, std::u16string_view path, bool active_only) noexcept {
    if (!base) return nullptr;
    const auto* cur = (base->class_id == 1) ? base->transform : base;
    if (!cur) return nullptr;
    if (path.empty()) return cur;

    // Unity Transform.Find treats paths strictly relative to base (leading '/' does not jump to root).
    size_t pos = 0;
    if (path[0] == u'/') {
        return nullptr;
    }
    while (pos < path.size() && cur) {
        const size_t slash = path.find(u'/', pos);
        const std::u16string_view seg = (slash == std::u16string_view::npos)
                                            ? path.substr(pos)
                                            : path.substr(pos, slash - pos);
        pos = (slash == std::u16string_view::npos) ? path.size() : slash + 1;
        if (seg.empty() || seg == u".") continue;
        if (seg == u"..") {
            cur = cur->parent;
            continue;
        }
        const NativeAssetObject* next = nullptr;
        for (const auto* ch : cur->children) {
            if (!ch) continue;
            const auto* go = ch->owner_go;
            if (active_only && go && !go->active_self) continue;
            const std::u16string& name =
                (go && !go->name_utf16.empty()) ? go->name_utf16 : ch->name_utf16;
            if (name == seg) {
                next = ch;
                break;
            }
        }
        cur = next;
    }
    return cur;
}

void UnityObjectBridge::awaken_hierarchy_immediate(proscenia_script_host_t* host,
                                                   NativeAssetObject* root) {
    if (!host || !root || !host->vtable || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    NativeAssetObject* root_go = (root->class_id == 1) ? root : root->owner_go;
    if (!root_go) return;
    std::vector<NativeAssetObject*> behaviours;
    std::unordered_set<NativeAssetObject*> visited;
    auto collect = [&](auto&& fn, NativeAssetObject* go, int depth) -> void {
        if (!go || depth > 32 || !visited.insert(go).second) return;
        for (auto* c : go->components) {
            if (c && c->class_id == 114 && !c->is_prefab_template &&
                c->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                behaviours.push_back(c);
            }
        }
        if (go->transform) {
            for (auto* ch : go->transform->children) {
                if (ch && ch->owner_go) fn(fn, ch->owner_go, depth + 1);
            }
        }
    };
    collect(collect, root_go, 0);

    auto invoke_phase = [&](const char* method_name, int phase) {
        for (auto* nat : behaviours) {
            if (!nat->owner_go || !is_go_hierarchy_active(nat->owner_go)) continue;
            if (phase == 0 && nat->awake_called) continue;
            if (phase == 1 && (!nat->enabled || nat->on_enable_called)) continue;
            if (phase == 0) nat->awake_called = true;
            else nat->on_enable_called = true;

            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, nat->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
                obj == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
                cls == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, cls, method_name, 0u, &m) == PROSCENIA_SCRIPT_OK &&
                m != PROSCENIA_VM_HANDLE_NULL) {
                char err_buf[512] = {};
                proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
                if (host->vtable->invoke_method(host, m, obj, 0u, nullptr, nullptr, &err) !=
                    PROSCENIA_SCRIPT_OK) {
                    log_message(LogLevel::Warning,
                                std::string("Behaviour.") + method_name + " warning (" +
                                    nat->script_full_name + "): " + err_buf);
                }
            }
        }
    };
    invoke_phase("Awake", 0);
    invoke_phase("OnEnable", 1);
}

void UnityObjectBridge::pump_async_operations(proscenia_script_host_t* host) {
    if (!host || !host->vtable || !host->vtable->resolve_handle || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    if (!pending_video_events_.empty() && host->vtable->get_object_class) {
        std::vector<PendingVideoEvent> vbatch;
        vbatch.swap(pending_video_events_);
        std::vector<PendingVideoEvent> next_vbatch;
        for (auto ev : vbatch) {
            if (!ev.native || ev.native->vp_generation != ev.generation) continue;
            if (ev.delay_ticks > 0) {
                --ev.delay_ticks;
                next_vbatch.push_back(ev);
                continue;
            }
            if (ev.kind == VideoEventKind::Started) {
                ev.native->vp_time = 0.05;
            } else if (ev.kind == VideoEventKind::LoopPointReached && !ev.native->vp_loop) {
                ev.native->vp_time = 0.25;
                ev.native->vp_playing = false;
            }
            const char* cb_name = nullptr;
            if (ev.kind == VideoEventKind::PrepareCompleted) {
                cb_name = "InvokePrepareCompletedCallback_Internal";
            } else if (ev.kind == VideoEventKind::Started) {
                cb_name = "InvokeStartedCallback_Internal";
            } else {
                cb_name = "InvokeLoopPointReachedCallback_Internal";
            }
            if (ev.native->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t vp_obj = PROSCENIA_VM_HANDLE_NULL;
                proscenia_vm_class_t vp_cls = PROSCENIA_VM_HANDLE_NULL;
                proscenia_vm_method_t m_cb = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->resolve_handle(host, ev.native->gc_handle, &vp_obj) ==
                        PROSCENIA_SCRIPT_OK &&
                    vp_obj != PROSCENIA_VM_HANDLE_NULL &&
                    host->vtable->get_object_class(host, vp_obj, &vp_cls) == PROSCENIA_SCRIPT_OK &&
                    host->vtable->find_method(host, vp_cls, cb_name, 1u, &m_cb) ==
                        PROSCENIA_SCRIPT_OK &&
                    m_cb != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_value_t arg{};
                    arg.kind = PROSCENIA_VAL_OBJECT;
                    arg.as.obj = vp_obj;
                    char err_buf[512] = {};
                    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
                    const auto st = host->vtable->invoke_method(host, m_cb, PROSCENIA_VM_HANDLE_NULL,
                                                                1u, &arg, nullptr, &err);
                    if (st != PROSCENIA_SCRIPT_OK) {
                        log_message(LogLevel::Warning,
                                    std::string("VideoPlayer callback ") + cb_name +
                                        " error: " + err_buf);
                    }
                } else {
                    log_message(LogLevel::Warning,
                                std::string("VideoPlayer callback not found: ") + cb_name);
                }
            } else {
                log_message(LogLevel::Warning,
                            std::string("VideoPlayer missing gc_handle for ") + cb_name);
            }
            if (ev.kind == VideoEventKind::Started && ev.native->vp_playing &&
                !ev.native->vp_loop) {
                // Keep vp_playing true through several frames so scripts polling isPlaying
                // reliably observe true -> false before LoopPointReached fires.
                next_vbatch.push_back(
                    {ev.native, VideoEventKind::LoopPointReached, ev.generation, 8});
            }
            if (ev.kind == VideoEventKind::PrepareCompleted && ev.native->vp_playing &&
                !ev.native->vp_loop) {
                next_vbatch.push_back({ev.native, VideoEventKind::Started, ev.generation, 2});
            }
        }
        for (const auto& nv : next_vbatch) {
            pending_video_events_.push_back(nv);
        }
    }
    if (pending_async_ops_.empty()) {
        return;
    }
    const auto cls_op = resolve_class(host, "UnityEngine.CoreModule", "UnityEngine",
                                      "AsyncOperation");
    proscenia_vm_method_t m_complete = PROSCENIA_VM_HANDLE_NULL;
    if (cls_op != PROSCENIA_VM_HANDLE_NULL) {
        (void)host->vtable->find_method(host, cls_op, "InvokeCompletionEvent", 0u, &m_complete);
    }
    std::vector<PendingAsyncOp> batch;
    batch.swap(pending_async_ops_);
    for (auto& op : batch) {
        if (op.native && op.native->owner_go) {
            awaken_hierarchy_immediate(host, op.native->owner_go);
        }
        if (op.op_gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t op_obj = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, op.op_gc_handle, &op_obj) == PROSCENIA_SCRIPT_OK &&
                op_obj != PROSCENIA_VM_HANDLE_NULL && m_complete != PROSCENIA_VM_HANDLE_NULL) {
                char err_buf[512] = {};
                proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
                const auto st =
                    host->vtable->invoke_method(host, m_complete, op_obj, 0u, nullptr, nullptr, &err);
                if (st != PROSCENIA_SCRIPT_OK) {
                    log_message(LogLevel::Error,
                                std::string("AsyncOperation.InvokeCompletionEvent error: ") + err_buf);
                }
            }
            if (host->vtable->release_handle) {
                host->vtable->release_handle(host, op.op_gc_handle);
            }
        }
    }
}

void UnityObjectBridge::set_mouse_button(int button, bool down) noexcept {
    if (button < 0 || button >= 5) return;
    if (down && !input_.mouse_held[button]) {
        input_.mouse_down[button] = true;
        input_.any_key_down = true;
    } else if (!down && input_.mouse_held[button]) {
        input_.mouse_up[button] = true;
    }
    input_.mouse_held[button] = down;
}

void UnityObjectBridge::set_key(int unity_keycode, bool down) noexcept {
    if (down) {
        if (!input_.keys_held.contains(unity_keycode)) {
            input_.keys_down.insert(unity_keycode);
            input_.any_key_down = true;
        }
        input_.keys_held.insert(unity_keycode);
    } else {
        if (input_.keys_held.contains(unity_keycode)) {
            input_.keys_up.insert(unity_keycode);
        }
        input_.keys_held.erase(unity_keycode);
    }
}

void UnityObjectBridge::end_input_frame() noexcept {
    for (int i = 0; i < 5; ++i) {
        input_.mouse_down[i] = false;
        input_.mouse_up[i] = false;
    }
    input_.keys_down.clear();
    input_.keys_up.clear();
    input_.any_key_down = false;
    input_.scroll_x = 0.0f;
    input_.scroll_y = 0.0f;
}

void invoke_behaviour_sync_phase(proscenia_script_host_t* host, NativeAssetObject* comp,
                                 const char* method_name) {
    if (!host || !comp || !host->vtable->resolve_handle || !host->vtable->get_object_class ||
        !host->vtable->find_method || !host->vtable->invoke_method ||
        comp->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
        return;
    }
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, comp->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
        obj == PROSCENIA_VM_HANDLE_NULL) {
        return;
    }
    proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
        cls == PROSCENIA_VM_HANDLE_NULL) {
        return;
    }
    proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->find_method(host, cls, method_name, 0u, &m) == PROSCENIA_SCRIPT_OK &&
        m != PROSCENIA_VM_HANDLE_NULL) {
        char err_buf[512] = {};
        proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
        if (host->vtable->invoke_method(host, m, obj, 0u, nullptr, nullptr, &err) !=
            PROSCENIA_SCRIPT_OK) {
            log_message(LogLevel::Warning, std::string("Behaviour.") + method_name + " warning (" +
                                               comp->script_full_name + "): " + err_buf);
        }
    }
}

void wake_go_subtree_on_activate(proscenia_script_host_t* host, NativeAssetObject* go_nat, int depth) {
    if (!host || !go_nat || go_nat->is_prefab_template || depth > 16) return;
    if (!go_nat->active_self) return;
    const auto comps = go_nat->components;
    for (auto* comp : comps) {
        if (!comp || comp->class_id != 114 || comp->is_prefab_template) continue;
        if (!comp->awake_called) {
            comp->awake_called = true;
            invoke_behaviour_sync_phase(host, comp, "Awake");
        }
        if (comp->enabled && !comp->on_enable_called) {
            comp->on_enable_called = true;
            invoke_behaviour_sync_phase(host, comp, "OnEnable");
        }
    }
    if (go_nat->transform) {
        const auto children = go_nat->transform->children;
        for (auto* ch_tr : children) {
            if (ch_tr && ch_tr->owner_go) {
                wake_go_subtree_on_activate(host, ch_tr->owner_go, depth + 1);
            }
        }
    }
}

void disable_go_subtree_on_deactivate(proscenia_script_host_t* host, NativeAssetObject* go_nat,
                                      int depth) {
    if (!host || !go_nat || go_nat->is_prefab_template || depth > 16) return;
    const auto comps = go_nat->components;
    for (auto* comp : comps) {
        if (!comp || comp->class_id != 114 || comp->is_prefab_template) continue;
        if (comp->on_enable_called) {
            comp->on_enable_called = false;
            invoke_behaviour_sync_phase(host, comp, "OnDisable");
        }
    }
    if (go_nat->transform) {
        const auto children = go_nat->transform->children;
        for (auto* ch_tr : children) {
            if (ch_tr && ch_tr->owner_go && ch_tr->owner_go->active_self) {
                disable_go_subtree_on_deactivate(host, ch_tr->owner_go, depth + 1);
            }
        }
    }
}

void UnityObjectBridge::awaken_instantiated_behaviours(proscenia_script_host_t* host) {
    if (!host || !host->vtable || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    auto run_phase = [&](const char* method_name, int phase) {
        const size_t n = objects_.size();
        std::vector<NativeAssetObject*> order;
        order.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            auto* nat = objects_[i].get();
            if (!nat || nat->class_id != 114 || !nat->owner_go || nat->is_prefab_template ||
                nat->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            order.push_back(nat);
        }
        std::stable_sort(order.begin(), order.end(),
                         [](const NativeAssetObject* a, const NativeAssetObject* b) {
                             return a->execution_order < b->execution_order;
                         });
        for (auto* nat : order) {
            if (!nat->owner_go || !is_go_hierarchy_active(nat->owner_go)) continue;
            if (phase == 0) {
                if (!nat->awake_called) {
                    nat->awake_called = true;
                    invoke_behaviour_sync_phase(host, nat, "Awake");
                }
                // Match Unity's documented per-object Awake -> OnEnable pairing across
                // Script Execution Order so lower-order behaviours run OnEnable before
                // higher-order Awake() methods mutate their initialized state.
                if (nat->owner_go && is_go_hierarchy_active(nat->owner_go) && nat->enabled &&
                    !nat->on_enable_called) {
                    nat->on_enable_called = true;
                    invoke_behaviour_sync_phase(host, nat, "OnEnable");
                }
                continue;
            }
            if (phase == 2 && (!nat->enabled || nat->start_called)) continue;
            nat->start_called = true;

            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, nat->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
                obj == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
                cls == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, cls, method_name, 0u, &m) == PROSCENIA_SCRIPT_OK &&
                m != PROSCENIA_VM_HANDLE_NULL) {
                char err_buf[512] = {};
                proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
                if (host->vtable->invoke_method(host, m, obj, 0u, nullptr, nullptr, &err) !=
                    PROSCENIA_SCRIPT_OK) {
                    log_message(LogLevel::Warning,
                                std::string("Behaviour.") + method_name + " warning (" +
                                    nat->script_full_name + "): " + err_buf);
                }
            }
        }
    };
    run_phase("Awake", 0);
    run_phase("Start", 2);
}

bool UnityObjectBridge::invoke_audio_pcm_reader(proscenia_script_host_t* host,
                                                const NativeAssetObject& clip,
                                                uint32_t frame_count,
                                                std::vector<float>& out_interleaved) const {
    out_interleaved.clear();
    if (!host || !host->vtable || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method || !host->vtable->create_float_array ||
        !host->vtable->get_array_data || !host->vtable->retain_handle) {
        return false;
    }
    if (!clip.audio_is_stream || clip.gc_handle == PROSCENIA_VM_HANDLE_NULL ||
        clip.audio_channels <= 0 || frame_count == 0u) {
        return false;
    }
    proscenia_vm_object_t clip_obj = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, clip.gc_handle, &clip_obj) != PROSCENIA_SCRIPT_OK ||
        clip_obj == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->get_object_class(host, clip_obj, &cls) != PROSCENIA_SCRIPT_OK ||
        cls == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    proscenia_vm_method_t m_invoke = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->find_method(host, cls, "InvokePCMReaderCallback_Internal", 1u, &m_invoke) !=
            PROSCENIA_SCRIPT_OK ||
        m_invoke == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }

    const uint32_t total_floats = frame_count * static_cast<uint32_t>(clip.audio_channels);
    proscenia_vm_object_t arr_obj = PROSCENIA_VM_HANDLE_NULL;
    if (clip.audio_pcm_buf_gc != PROSCENIA_VM_HANDLE_NULL && clip.audio_pcm_buf_len == total_floats) {
        if (host->vtable->resolve_handle(host, clip.audio_pcm_buf_gc, &arr_obj) !=
            PROSCENIA_SCRIPT_OK) {
            arr_obj = PROSCENIA_VM_HANDLE_NULL;
        }
    }
    if (arr_obj == PROSCENIA_VM_HANDLE_NULL) {
        if (clip.audio_pcm_buf_gc != PROSCENIA_VM_HANDLE_NULL && host->vtable->release_handle) {
            host->vtable->release_handle(host, clip.audio_pcm_buf_gc);
            clip.audio_pcm_buf_gc = PROSCENIA_VM_HANDLE_NULL;
            clip.audio_pcm_buf_len = 0;
        }
        char err_buf[256] = {};
        proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
        if (host->vtable->create_float_array(host, total_floats, &arr_obj, &err) !=
                PROSCENIA_SCRIPT_OK ||
            arr_obj == PROSCENIA_VM_HANDLE_NULL) {
            return false;
        }
        proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->retain_handle(host, arr_obj, 0, &gh) == PROSCENIA_SCRIPT_OK &&
            gh != PROSCENIA_VM_HANDLE_NULL) {
            clip.audio_pcm_buf_gc = gh;
            clip.audio_pcm_buf_len = total_floats;
        }
    }

    proscenia_value_t arg{};
    arg.kind = PROSCENIA_VAL_OBJECT;
    arg.as.obj = arr_obj;
    char err_buf[512] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    if (host->vtable->invoke_method(host, m_invoke, clip_obj, 1u, &arg, nullptr, &err) !=
        PROSCENIA_SCRIPT_OK) {
        return false;
    }

    const void* raw_ptr = nullptr;
    size_t arr_len = 0;
    size_t elem_sz = 0;
    if (host->vtable->get_array_data(host, arr_obj, &raw_ptr, &arr_len, &elem_sz) !=
            PROSCENIA_SCRIPT_OK ||
        !raw_ptr || elem_sz != sizeof(float) || arr_len == 0) {
        return false;
    }
    const auto* src = static_cast<const float*>(raw_ptr);
    out_interleaved.assign(src, src + arr_len);
    return true;
}

void UnityObjectBridge::invoke_application_quit(proscenia_script_host_t* host) {
    if (!host || !host->vtable || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    const size_t n = objects_.size();
    std::vector<NativeAssetObject*> order;
    order.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        auto* nat = objects_[i].get();
        if (!nat || nat->class_id != 114 || nat->is_prefab_template ||
            nat->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
            continue;
        }
        order.push_back(nat);
    }
    std::stable_sort(order.begin(), order.end(),
                     [](const NativeAssetObject* a, const NativeAssetObject* b) {
                         return a->execution_order < b->execution_order;
                     });
    for (auto* nat : order) {
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, nat->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
            obj == PROSCENIA_VM_HANDLE_NULL) {
            continue;
        }
        proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
            cls == PROSCENIA_VM_HANDLE_NULL) {
            continue;
        }
        proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, cls, "OnApplicationQuit", 0u, &m) == PROSCENIA_SCRIPT_OK &&
            m != PROSCENIA_VM_HANDLE_NULL) {
            char err_buf[512] = {};
            proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
            if (host->vtable->invoke_method(host, m, obj, 0u, nullptr, nullptr, &err) !=
                PROSCENIA_SCRIPT_OK) {
                log_message(LogLevel::Warning,
                            "Behaviour.OnApplicationQuit warning (" + nat->script_full_name +
                                "): " + err_buf);
            }
        }
    }
}

void UnityObjectBridge::release_coroutine_handles(proscenia_script_host_t* host,
                                                    ActiveCoroutine& co) {
    if (!host || !host->vtable || !host->vtable->release_handle) {
        co.coroutine_gc = PROSCENIA_VM_HANDLE_NULL;
        co.waiting_co_gc = PROSCENIA_VM_HANDLE_NULL;
        co.waiting_async_gc = PROSCENIA_VM_HANDLE_NULL;
        co.stack.clear();
        return;
    }
    if (co.coroutine_gc != PROSCENIA_VM_HANDLE_NULL) {
        host->vtable->release_handle(host, co.coroutine_gc);
        co.coroutine_gc = PROSCENIA_VM_HANDLE_NULL;
    }
    if (co.waiting_co_gc != PROSCENIA_VM_HANDLE_NULL) {
        host->vtable->release_handle(host, co.waiting_co_gc);
        co.waiting_co_gc = PROSCENIA_VM_HANDLE_NULL;
    }
    if (co.waiting_async_gc != PROSCENIA_VM_HANDLE_NULL) {
        host->vtable->release_handle(host, co.waiting_async_gc);
        co.waiting_async_gc = PROSCENIA_VM_HANDLE_NULL;
    }
    for (auto gh : co.stack) {
        if (gh != PROSCENIA_VM_HANDLE_NULL) {
            host->vtable->release_handle(host, gh);
        }
    }
    co.stack.clear();
}

void UnityObjectBridge::inspect_coroutine_yield(proscenia_script_host_t* host, size_t co_index,
                                                proscenia_vm_object_t enum_obj,
                                                proscenia_vm_class_t enum_cls, int depth) {
    if (!host || !host->vtable || depth > 8 || co_index >= coroutines_.size() ||
        coroutines_[co_index].cancelled || !host->vtable->find_method ||
        !host->vtable->invoke_method || !host->vtable->get_object_class ||
        !host->vtable->retain_handle) {
        return;
    }
    proscenia_vm_method_t m_cur = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->find_method(host, enum_cls, "System.Collections.IEnumerator.get_Current", 0u,
                                  &m_cur) != PROSCENIA_SCRIPT_OK ||
        m_cur == PROSCENIA_VM_HANDLE_NULL) {
        if (host->vtable->find_method(host, enum_cls, "get_Current", 0u, &m_cur) !=
                PROSCENIA_SCRIPT_OK ||
            m_cur == PROSCENIA_VM_HANDLE_NULL) {
            return;
        }
    }
    char ebuf[256] = {};
    proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
    proscenia_value_t cv{};
    if (host->vtable->invoke_method(host, m_cur, enum_obj, 0u, nullptr, &cv, &eb) !=
            PROSCENIA_SCRIPT_OK ||
        cv.kind != PROSCENIA_VAL_OBJECT || cv.as.obj == PROSCENIA_VM_HANDLE_NULL) {
        return;
    }
    proscenia_vm_class_t ccls = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->get_object_class(host, cv.as.obj, &ccls) != PROSCENIA_SCRIPT_OK ||
        ccls == PROSCENIA_VM_HANDLE_NULL) {
        return;
    }
    const proscenia_vm_class_t cls_wfs =
        resolve_class(host, "UnityEngine.CoreModule", "UnityEngine", "WaitForSeconds");
    if (cls_wfs != PROSCENIA_VM_HANDLE_NULL && ccls == cls_wfs && host->vtable->get_field_bytes) {
        float secs = 0.0f;
        size_t got = 0;
        if (host->vtable->get_field_bytes(host, cv.as.obj, "m_Seconds", &secs, sizeof(secs),
                                          &got) == PROSCENIA_SCRIPT_OK &&
            got == sizeof(float) && secs > 0.0f) {
            coroutines_[co_index].wait_timer = secs;
        }
        return;
    }
    const proscenia_vm_class_t cls_co =
        resolve_class(host, "UnityEngine.CoreModule", "UnityEngine", "Coroutine");
    if (cls_co != PROSCENIA_VM_HANDLE_NULL && ccls == cls_co) {
        // Wait only if the target coroutine is still alive.
        bool target_alive = false;
        if (host->vtable->resolve_handle) {
            for (size_t j = 0; j < coroutines_.size(); ++j) {
                if (coroutines_[j].cancelled || coroutines_[j].coroutine_gc == PROSCENIA_VM_HANDLE_NULL)
                    continue;
                proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->resolve_handle(host, coroutines_[j].coroutine_gc, &resolved) ==
                        PROSCENIA_SCRIPT_OK &&
                    resolved == cv.as.obj) {
                    target_alive = true;
                    break;
                }
            }
        }
        if (target_alive) {
            proscenia_vm_gc_handle_t wgh = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->retain_handle(host, cv.as.obj, 0, &wgh) == PROSCENIA_SCRIPT_OK &&
                wgh != PROSCENIA_VM_HANDLE_NULL) {
                coroutines_[co_index].waiting_co_gc = wgh;
            }
        }
        return;
    }
    proscenia_vm_method_t m_mn = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->find_method(host, ccls, "MoveNext", 0u, &m_mn) != PROSCENIA_SCRIPT_OK ||
        m_mn == PROSCENIA_VM_HANDLE_NULL) {
        // Check AsyncOperation (not an IEnumerator, polls get_isDone).
        proscenia_vm_method_t m_done = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, ccls, "get_isDone", 0u, &m_done) == PROSCENIA_SCRIPT_OK &&
            m_done != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_value_t drv{};
            if (host->vtable->invoke_method(host, m_done, cv.as.obj, 0u, nullptr, &drv, &eb) ==
                    PROSCENIA_SCRIPT_OK &&
                drv.as.b == 0) {
                proscenia_vm_gc_handle_t agh = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->retain_handle(host, cv.as.obj, 0, &agh) == PROSCENIA_SCRIPT_OK &&
                    agh != PROSCENIA_VM_HANDLE_NULL) {
                    coroutines_[co_index].waiting_async_gc = agh;
                }
            }
        }
        return;
    }
    // Nested IEnumerator or CustomYieldInstruction (WaitUntil/WaitWhile/WaitForSecondsRealtime).
    if (coroutines_[co_index].stack.size() >= 16u) {
        return;
    }
    proscenia_vm_gc_handle_t sub_gh = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->retain_handle(host, cv.as.obj, 0, &sub_gh) != PROSCENIA_SCRIPT_OK ||
        sub_gh == PROSCENIA_VM_HANDLE_NULL) {
        return;
    }
    coroutines_[co_index].stack.push_back(sub_gh);
    proscenia_vm_method_t m_kw = PROSCENIA_VM_HANDLE_NULL;
    const bool is_custom_yield =
        (host->vtable->find_method(host, ccls, "get_keepWaiting", 0u, &m_kw) == PROSCENIA_SCRIPT_OK &&
         m_kw != PROSCENIA_VM_HANDLE_NULL);
    // Regular nested IEnumerator starts stepping immediately (matches Unity StartCoroutine docs).
    if (!is_custom_yield) {
        proscenia_value_t srv{};
        ebuf[0] = '\0';
        const auto sst = host->vtable->invoke_method(host, m_mn, cv.as.obj, 0u, nullptr, &srv, &eb);
        if (co_index >= coroutines_.size() || coroutines_[co_index].cancelled) {
            return;
        }
        if (sst != PROSCENIA_SCRIPT_OK) {
            log_message(LogLevel::Warning,
                        std::string("Nested coroutine MoveNext warning: ") + ebuf);
            if (!coroutines_[co_index].stack.empty()) {
                const auto popped = coroutines_[co_index].stack.back();
                coroutines_[co_index].stack.pop_back();
                if (host->vtable->release_handle && popped != PROSCENIA_VM_HANDLE_NULL) {
                    host->vtable->release_handle(host, popped);
                }
            }
        } else if (srv.as.b == 0) {
            if (!coroutines_[co_index].stack.empty()) {
                const auto popped = coroutines_[co_index].stack.back();
                coroutines_[co_index].stack.pop_back();
                if (host->vtable->release_handle && popped != PROSCENIA_VM_HANDLE_NULL) {
                    host->vtable->release_handle(host, popped);
                }
            }
        } else {
            inspect_coroutine_yield(host, co_index, cv.as.obj, ccls, depth + 1);
        }
    }
}

void UnityObjectBridge::tick_coroutines(proscenia_script_host_t* host, float delta_seconds) {
    if (delta_seconds > 0.0f && delta_seconds < 0.25f) {
        last_delta_time_ = delta_seconds;
    }
    if (!host || !host->vtable || coroutines_.empty() || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    const size_t n = coroutines_.size();
    for (size_t i = 0; i < n; ++i) {
        if (coroutines_[i].cancelled || coroutines_[i].stack.empty()) {
            coroutines_[i].cancelled = true;
            continue;
        }
        if (coroutines_[i].owner && coroutines_[i].owner->owner_go &&
            !is_go_hierarchy_active(coroutines_[i].owner->owner_go)) {
            continue;
        }
        if (coroutines_[i].wait_timer > 0.0f) {
            coroutines_[i].wait_timer -= (delta_seconds > 0.0f ? delta_seconds : 0.0f);
            if (coroutines_[i].wait_timer > 0.0f) continue;
            coroutines_[i].wait_timer = 0.0f;
        }
        if (coroutines_[i].waiting_co_gc != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t target_obj = PROSCENIA_VM_HANDLE_NULL;
            bool still_alive = false;
            if (host->vtable->resolve_handle(host, coroutines_[i].waiting_co_gc, &target_obj) ==
                    PROSCENIA_SCRIPT_OK &&
                target_obj != PROSCENIA_VM_HANDLE_NULL) {
                for (size_t j = 0; j < coroutines_.size(); ++j) {
                    if (coroutines_[j].cancelled ||
                        coroutines_[j].coroutine_gc == PROSCENIA_VM_HANDLE_NULL) {
                        continue;
                    }
                    proscenia_vm_object_t other = PROSCENIA_VM_HANDLE_NULL;
                    if (host->vtable->resolve_handle(host, coroutines_[j].coroutine_gc, &other) ==
                            PROSCENIA_SCRIPT_OK &&
                        other == target_obj) {
                        still_alive = true;
                        break;
                    }
                }
            }
            if (still_alive) continue;
            if (host->vtable->release_handle) {
                host->vtable->release_handle(host, coroutines_[i].waiting_co_gc);
            }
            coroutines_[i].waiting_co_gc = PROSCENIA_VM_HANDLE_NULL;
        }
        if (coroutines_[i].waiting_async_gc != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t op_obj = PROSCENIA_VM_HANDLE_NULL;
            bool done = true;
            if (host->vtable->resolve_handle(host, coroutines_[i].waiting_async_gc, &op_obj) ==
                    PROSCENIA_SCRIPT_OK &&
                op_obj != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_class_t ocls = PROSCENIA_VM_HANDLE_NULL;
                proscenia_vm_method_t m_done = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->get_object_class(host, op_obj, &ocls) == PROSCENIA_SCRIPT_OK &&
                    host->vtable->find_method(host, ocls, "get_isDone", 0u, &m_done) ==
                        PROSCENIA_SCRIPT_OK &&
                    m_done != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_value_t drv{};
                    char ebuf[128] = {};
                    proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
                    if (host->vtable->invoke_method(host, m_done, op_obj, 0u, nullptr, &drv, &eb) ==
                            PROSCENIA_SCRIPT_OK &&
                        drv.as.b == 0) {
                        done = false;
                    }
                }
            }
            if (!done) continue;
            if (host->vtable->release_handle) {
                host->vtable->release_handle(host, coroutines_[i].waiting_async_gc);
            }
            coroutines_[i].waiting_async_gc = PROSCENIA_VM_HANDLE_NULL;
        }

        // Step the top of wait_stack; if a nested IEnumerator/CustomYieldInstruction completes,
        // pop it and immediately resume its parent in the same frame.
        int unwind_guard = 0;
        while (!coroutines_[i].cancelled && !coroutines_[i].stack.empty() && unwind_guard++ < 16) {
            const proscenia_vm_gc_handle_t top_gh = coroutines_[i].stack.back();
            proscenia_vm_object_t enum_obj = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, top_gh, &enum_obj) != PROSCENIA_SCRIPT_OK ||
                enum_obj == PROSCENIA_VM_HANDLE_NULL) {
                coroutines_[i].stack.pop_back();
                if (host->vtable->release_handle && top_gh != PROSCENIA_VM_HANDLE_NULL) {
                    host->vtable->release_handle(host, top_gh);
                }
                continue;
            }
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_method_t m_next = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->get_object_class(host, enum_obj, &cls) != PROSCENIA_SCRIPT_OK ||
                host->vtable->find_method(host, cls, "MoveNext", 0u, &m_next) != PROSCENIA_SCRIPT_OK) {
                coroutines_[i].stack.pop_back();
                if (host->vtable->release_handle && top_gh != PROSCENIA_VM_HANDLE_NULL) {
                    host->vtable->release_handle(host, top_gh);
                }
                continue;
            }
            const bool is_root = (coroutines_[i].stack.size() == 1u);
            char ebuf[256] = {};
            proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
            proscenia_value_t rv{};
            const auto st =
                host->vtable->invoke_method(host, m_next, enum_obj, 0u, nullptr, &rv, &eb);
            if (st != PROSCENIA_SCRIPT_OK) {
                log_message(LogLevel::Warning,
                            std::string("Coroutine.MoveNext warning: ") + ebuf);
                coroutines_[i].cancelled = true;
                break;
            }
            if (rv.as.b == 0) {
                if (!coroutines_[i].stack.empty()) {
                    const auto popped = coroutines_[i].stack.back();
                    coroutines_[i].stack.pop_back();
                    if (host->vtable->release_handle && popped != PROSCENIA_VM_HANDLE_NULL) {
                        host->vtable->release_handle(host, popped);
                    }
                }
                if (is_root || coroutines_[i].stack.empty()) {
                    coroutines_[i].cancelled = true;
                    break;
                }
                // Parent resumes right away on the same frame.
                continue;
            }
            // If this is a CustomYieldInstruction, leave it on the stack without inspecting Current.
            proscenia_vm_method_t m_kw = PROSCENIA_VM_HANDLE_NULL;
            if (!is_root &&
                host->vtable->find_method(host, cls, "get_keepWaiting", 0u, &m_kw) ==
                    PROSCENIA_SCRIPT_OK &&
                m_kw != PROSCENIA_VM_HANDLE_NULL) {
                break;
            }
            inspect_coroutine_yield(host, i, enum_obj, cls, 0);
            break;
        }
    }
    size_t write = 0;
    for (size_t read = 0; read < coroutines_.size(); ++read) {
        if (coroutines_[read].cancelled) {
            release_coroutine_handles(host, coroutines_[read]);
        } else {
            if (write != read) coroutines_[write] = std::move(coroutines_[read]);
            ++write;
        }
    }
    coroutines_.resize(write);
}

void UnityObjectBridge::notify_canvas_group_changed(proscenia_script_host_t* host,
                                                    NativeAssetObject* root_go) {
    if (!host || !host->vtable || !root_go || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    std::unordered_set<NativeAssetObject*> visited;
    auto dfs = [&](auto&& fn, NativeAssetObject* go, int depth) -> void {
        if (!go || depth > 24 || !visited.insert(go).second) return;
        for (auto* c : go->components) {
            if (!c || c->class_id != 114 || c->is_prefab_template ||
                c->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, c->gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
                obj != PROSCENIA_VM_HANDLE_NULL &&
                host->vtable->get_object_class(host, obj, &cls) == PROSCENIA_SCRIPT_OK &&
                host->vtable->find_method(host, cls, "OnCanvasGroupChanged", 0u, &m) ==
                    PROSCENIA_SCRIPT_OK &&
                m != PROSCENIA_VM_HANDLE_NULL) {
                char ebuf[128] = {};
                proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
                (void)host->vtable->invoke_method(host, m, obj, 0u, nullptr, nullptr, &eb);
            }
        }
        if (go->transform) {
            for (auto* ch : go->transform->children) {
                if (ch && ch->owner_go) fn(fn, ch->owner_go, depth + 1);
            }
        }
    };
    dfs(dfs, root_go, 0);
}

const NativeAssetObject* UnityObjectBridge::find_by_instance_id(
    int32_t instance_id) const noexcept {
    if (instance_id == 0) return nullptr;
    for (const auto& up : objects_) {
        if (up && up->instance_id == instance_id) return up.get();
    }
    return nullptr;
}

void UnityObjectBridge::step_animators(proscenia_script_host_t* host, float dt) {
    if (!host || !host->vtable || animators_.empty() || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    struct RawAnimStateInfo {
        int32_t m_Name = 0;
        int32_t m_Path = 0;
        float m_NormalizedTime = 0.0f;
        float m_Length = 0.0f;
        float m_Speed = 1.0f;
        float m_SpeedMultiplier = 1.0f;
        int32_t m_Tag = 0;
        int32_t m_Loop = 0;
    };
    auto make_state_info_obj = [&](const NativeAnimState& st, float clip_len,
                                   bool looping, float state_time) -> proscenia_vm_object_t {
        if (cls_anim_state_info_ == PROSCENIA_VM_HANDLE_NULL || !host->vtable->create_object ||
            !host->vtable->set_field_data) {
            return PROSCENIA_VM_HANDLE_NULL;
        }
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        char ebuf[128] = {};
        proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
        if (host->vtable->create_object(host, cls_anim_state_info_, &obj, &eb) !=
                PROSCENIA_SCRIPT_OK ||
            obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_VM_HANDLE_NULL;
        }
        RawAnimStateInfo raw{};
        raw.m_Name = static_cast<int32_t>(st.name_hash);
        raw.m_Path = static_cast<int32_t>(st.full_path_hash);
        raw.m_Length = clip_len > 0.0f ? clip_len : 1.0f;
        raw.m_Speed = st.speed;
        raw.m_SpeedMultiplier = 1.0f;
        raw.m_Loop = looping ? 1 : 0;
        raw.m_NormalizedTime = state_time / raw.m_Length;
        size_t need = 0;
        if (host->vtable->get_serializable_fields &&
            host->vtable->get_serializable_fields(host, cls_anim_state_info_, nullptr, 0, &need) ==
                PROSCENIA_SCRIPT_OK &&
            need > 0) {
            std::vector<proscenia_field_desc_t> flds(need);
            if (host->vtable->get_serializable_fields(host, cls_anim_state_info_, flds.data(), need,
                                                      &need) == PROSCENIA_SCRIPT_OK) {
                for (const auto& f : flds) {
                    if (!f.name) continue;
                    if (std::strcmp(f.name, "m_Name") == 0) {
                        host->vtable->set_field_data(host, obj, f.field_id, f.kind, &raw.m_Name, 4);
                    } else if (std::strcmp(f.name, "m_Path") == 0) {
                        host->vtable->set_field_data(host, obj, f.field_id, f.kind, &raw.m_Path, 4);
                    } else if (std::strcmp(f.name, "m_NormalizedTime") == 0) {
                        host->vtable->set_field_data(host, obj, f.field_id, f.kind,
                                                     &raw.m_NormalizedTime, 4);
                    } else if (std::strcmp(f.name, "m_Length") == 0) {
                        host->vtable->set_field_data(host, obj, f.field_id, f.kind, &raw.m_Length,
                                                     4);
                    } else if (std::strcmp(f.name, "m_Speed") == 0) {
                        host->vtable->set_field_data(host, obj, f.field_id, f.kind, &raw.m_Speed,
                                                     4);
                    } else if (std::strcmp(f.name, "m_SpeedMultiplier") == 0) {
                        host->vtable->set_field_data(host, obj, f.field_id, f.kind,
                                                     &raw.m_SpeedMultiplier, 4);
                    } else if (std::strcmp(f.name, "m_Tag") == 0) {
                        host->vtable->set_field_data(host, obj, f.field_id, f.kind, &raw.m_Tag, 4);
                    } else if (std::strcmp(f.name, "m_Loop") == 0) {
                        host->vtable->set_field_data(host, obj, f.field_id, f.kind, &raw.m_Loop, 4);
                    }
                }
            }
        }
        return obj;
    };

    for (auto& [anim_nat, ast] : animators_) {
        if (!anim_nat || !anim_nat->enabled || anim_nat->is_prefab_template || !ast.controller) {
            continue;
        }
        if (anim_nat->owner_go && !is_go_hierarchy_active(anim_nat->owner_go)) continue;
        auto cit = anim_controllers_.find(ast.controller);
        if (cit == anim_controllers_.end()) continue;
        const auto& ctrl = cit->second;
        if (ctrl.clips.empty()) continue;

        NativeAnimState cur_st{};
        if (ast.cur_state_index >= 0 &&
            static_cast<size_t>(ast.cur_state_index) < ctrl.states.size()) {
            cur_st = ctrl.states[static_cast<size_t>(ast.cur_state_index)];
        } else {
            cur_st.clip_index = 0;
        }
        float clip_len = 1.0f;
        bool looping = true;
        if (cur_st.clip_index >= 0 &&
            static_cast<size_t>(cur_st.clip_index) < ctrl.clips.size()) {
            const auto* clip_nat = ctrl.clips[static_cast<size_t>(cur_st.clip_index)];
            if (auto clit = anim_clips_.find(clip_nat); clit != anim_clips_.end()) {
                if (clit->second.stop_time > clit->second.start_time) {
                    clip_len = clit->second.stop_time - clit->second.start_time;
                }
                looping = clit->second.looping;
            }
        }

        if (!ast.initialized_smbs && !ctrl.behaviours.empty() &&
            anim_nat->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            ast.initialized_smbs = true;
            proscenia_vm_object_t anim_obj = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, anim_nat->gc_handle, &anim_obj) ==
                    PROSCENIA_SCRIPT_OK &&
                anim_obj != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t si_obj =
                    make_state_info_obj(cur_st, clip_len, looping, ast.state_time);
                for (const auto* smb : ctrl.behaviours) {
                    if (!smb || smb->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
                    proscenia_vm_object_t smb_obj = PROSCENIA_VM_HANDLE_NULL;
                    proscenia_vm_class_t smb_cls = PROSCENIA_VM_HANDLE_NULL;
                    proscenia_vm_method_t m_enter = PROSCENIA_VM_HANDLE_NULL;
                    if (host->vtable->resolve_handle(host, smb->gc_handle, &smb_obj) !=
                            PROSCENIA_SCRIPT_OK ||
                        !smb_obj ||
                        host->vtable->get_object_class(host, smb_obj, &smb_cls) !=
                            PROSCENIA_SCRIPT_OK ||
                        !smb_cls) {
                        continue;
                    }
                    if (host->vtable->find_method(host, smb_cls, "OnStateEnter", 3u, &m_enter) ==
                            PROSCENIA_SCRIPT_OK &&
                        m_enter != PROSCENIA_VM_HANDLE_NULL) {
                        proscenia_value_t args[3]{};
                        args[0].kind = PROSCENIA_VAL_OBJECT;
                        args[0].as.obj = anim_obj;
                        args[1].kind = PROSCENIA_VAL_OBJECT;
                        args[1].as.obj = si_obj;
                        args[2].kind = PROSCENIA_VAL_I32;
                        args[2].as.i32 = 0;
                        char ebuf[512] = {};
                        proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
                        if (host->vtable->invoke_method(host, m_enter, smb_obj, 3u, args, nullptr,
                                                        &eb) != PROSCENIA_SCRIPT_OK) {
                            log_message(LogLevel::Warning,
                                        "SMB.OnStateEnter warning (" + smb->script_full_name +
                                            "): " + ebuf);
                        }
                    }
                }
            }
        }
        ast.state_time += (dt > 0.0f ? dt : 0.0f) * (cur_st.speed > 0.0f ? cur_st.speed : 1.0f);
    }
}

void UnityObjectBridge::invoke_player_loop_callbacks(proscenia_script_host_t* host) {
    if (!host || !host->vtable || player_loop_callbacks_.empty() ||
        !host->vtable->resolve_handle || !host->vtable->get_object_class ||
        !host->vtable->find_method || !host->vtable->invoke_method) {
        return;
    }
    const size_t n = player_loop_callbacks_.size();
    for (size_t i = 0; i < n; ++i) {
        const auto gh = player_loop_callbacks_[i].delegate_gc;
        if (gh == PROSCENIA_VM_HANDLE_NULL) continue;
        proscenia_vm_object_t del_obj = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_class_t del_cls = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_inv = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, gh, &del_obj) != PROSCENIA_SCRIPT_OK || !del_obj ||
            host->vtable->get_object_class(host, del_obj, &del_cls) != PROSCENIA_SCRIPT_OK ||
            !del_cls ||
            host->vtable->find_method(host, del_cls, "Invoke", 0u, &m_inv) != PROSCENIA_SCRIPT_OK ||
            !m_inv) {
            continue;
        }
        char ebuf[512] = {};
        proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
        if (host->vtable->invoke_method(host, m_inv, del_obj, 0u, nullptr, nullptr, &eb) !=
            PROSCENIA_SCRIPT_OK) {
            log_message(LogLevel::Warning,
                        "PlayerLoop callback warning (" + player_loop_callbacks_[i].phase_name +
                            "): " + ebuf);
        }
    }
}

void UnityObjectBridge::tick_behaviour_update(proscenia_script_host_t* host,
                                              const std::string& full_name_filter) {
    if (!host || !host->vtable || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    // Snapshot count so Update() adding new objects doesn't invalidate iteration.
    const size_t n = objects_.size();
    std::vector<const NativeAssetObject*> order;
    order.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const auto* nat = objects_[i].get();
        if (!nat || nat->class_id != 114 || nat->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
        if (nat->is_prefab_template) continue;
        if (!full_name_filter.empty() && nat->script_full_name != full_name_filter) continue;
        order.push_back(nat);
    }
    std::stable_sort(order.begin(), order.end(),
                     [](const NativeAssetObject* a, const NativeAssetObject* b) {
                         return a->execution_order < b->execution_order;
                     });
    auto invoke_named = [&](const char* method_name) {
        for (const auto* nat : order) {
            if (!nat->enabled) continue;
            if (nat->owner_go && !is_go_hierarchy_active(nat->owner_go)) continue;
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, nat->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
                obj == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
                cls == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_method_t m_upd = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, cls, method_name, 0u, &m_upd) == PROSCENIA_SCRIPT_OK &&
                m_upd != PROSCENIA_VM_HANDLE_NULL) {
                char err_buf[512] = {};
                proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
                if (host->vtable->invoke_method(host, m_upd, obj, 0u, nullptr, nullptr, &err) !=
                    PROSCENIA_SCRIPT_OK) {
                    log_message(LogLevel::Error,
                                std::string("Behaviour.") + method_name + " error (" +
                                    nat->script_full_name + "): " + err_buf);
                }
            }
        }
    };
    step_animators(host, last_delta_time_);
    invoke_named("Update");
    invoke_named("LateUpdate");
    invoke_player_loop_callbacks(host);
}

bool UnityObjectBridge::invoke_button_click(proscenia_script_host_t* host,
                                            const NativeAssetObject* btn_comp,
                                            proscenia_error_buf_t* out_err) {
    if (!host || !host->vtable || !btn_comp || btn_comp->gc_handle == PROSCENIA_VM_HANDLE_NULL ||
        !host->vtable->resolve_handle || !host->vtable->get_object_class ||
        !host->vtable->find_method || !host->vtable->invoke_method) {
        return false;
    }
    proscenia_vm_object_t btn_obj = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, btn_comp->gc_handle, &btn_obj) != PROSCENIA_SCRIPT_OK ||
        btn_obj == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    proscenia_vm_class_t btn_cls = PROSCENIA_VM_HANDLE_NULL;
    if (btn_comp->is_toggle) {
        proscenia_vm_method_t m_get_on = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_set_on = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->get_object_class(host, btn_obj, &btn_cls) != PROSCENIA_SCRIPT_OK ||
            host->vtable->find_method(host, btn_cls, "get_isOn", 0u, &m_get_on) !=
                PROSCENIA_SCRIPT_OK ||
            host->vtable->find_method(host, btn_cls, "set_isOn", 1u, &m_set_on) !=
                PROSCENIA_SCRIPT_OK) {
            return false;
        }
        proscenia_value_t cur{};
        if (host->vtable->invoke_method(host, m_get_on, btn_obj, 0u, nullptr, &cur, out_err) !=
            PROSCENIA_SCRIPT_OK) {
            return false;
        }
        proscenia_value_t next{};
        next.kind = PROSCENIA_VAL_BOOL;
        next.as.b = cur.as.b ? 0u : 1u;
        return host->vtable->invoke_method(host, m_set_on, btn_obj, 1u, &next, nullptr, out_err) ==
               PROSCENIA_SCRIPT_OK;
    }
    if (btn_comp->is_dropdown) {
        void* dd_ptr = nullptr;
        if (host->vtable->get_field_ptr) {
            (void)host->vtable->get_field_ptr(host, btn_obj, "m_Dropdown", &dd_ptr);
        }
        if (dd_ptr) {
            proscenia_vm_method_t m_hide = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->get_object_class(host, btn_obj, &btn_cls) == PROSCENIA_SCRIPT_OK &&
                host->vtable->find_method(host, btn_cls, "Hide", 0u, &m_hide) == PROSCENIA_SCRIPT_OK &&
                m_hide != PROSCENIA_VM_HANDLE_NULL) {
                return host->vtable->invoke_method(host, m_hide, btn_obj, 0u, nullptr, nullptr,
                                                   out_err) == PROSCENIA_SCRIPT_OK;
            }
        }
        proscenia_vm_method_t m_show = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->get_object_class(host, btn_obj, &btn_cls) != PROSCENIA_SCRIPT_OK ||
            host->vtable->find_method(host, btn_cls, "Show", 0u, &m_show) != PROSCENIA_SCRIPT_OK) {
            return false;
        }
        uint8_t valid_tpl = 0;
        if (host->vtable->get_field_bytes) {
            size_t sz = 0;
            (void)host->vtable->get_field_bytes(host, btn_obj, "validTemplate", &valid_tpl, 1, &sz);
        }
        if (!valid_tpl) {
            proscenia_vm_method_t m_setup = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, btn_cls, "SetupTemplate", 0u, &m_setup) ==
                    PROSCENIA_SCRIPT_OK &&
                m_setup != PROSCENIA_VM_HANDLE_NULL) {
                char sbuf[256] = {};
                proscenia_error_buf_t serr{sbuf, sizeof(sbuf)};
                (void)host->vtable->invoke_method(host, m_setup, btn_obj, 0u, nullptr, nullptr,
                                                  &serr);
            }
        }
        return host->vtable->invoke_method(host, m_show, btn_obj, 0u, nullptr, nullptr, out_err) ==
               PROSCENIA_SCRIPT_OK;
    }
    proscenia_vm_method_t m_get_click = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->get_object_class(host, btn_obj, &btn_cls) != PROSCENIA_SCRIPT_OK ||
        host->vtable->find_method(host, btn_cls, "get_onClick", 0u, &m_get_click) !=
            PROSCENIA_SCRIPT_OK) {
        return false;
    }
    proscenia_value_t ev_val{};
    if (host->vtable->invoke_method(host, m_get_click, btn_obj, 0u, nullptr, &ev_val, out_err) !=
            PROSCENIA_SCRIPT_OK ||
        ev_val.as.obj == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    proscenia_vm_class_t ev_cls = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_method_t m_invoke = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->get_object_class(host, ev_val.as.obj, &ev_cls) != PROSCENIA_SCRIPT_OK ||
        host->vtable->find_method(host, ev_cls, "Invoke", 0u, &m_invoke) != PROSCENIA_SCRIPT_OK) {
        return false;
    }
    return host->vtable->invoke_method(host, m_invoke, ev_val.as.obj, 0u, nullptr, nullptr,
                                       out_err) == PROSCENIA_SCRIPT_OK;
}

bool UnityObjectBridge::invoke_slider_set(proscenia_script_host_t* host,
                                          const NativeAssetObject* slider_comp,
                                          float normalized_value,
                                          proscenia_error_buf_t* out_err) {
    if (!host || !host->vtable || !slider_comp || slider_comp->gc_handle == PROSCENIA_VM_HANDLE_NULL ||
        !host->vtable->resolve_handle || !host->vtable->get_object_class ||
        !host->vtable->find_method || !host->vtable->invoke_method) {
        return false;
    }
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, slider_comp->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
        obj == PROSCENIA_VM_HANDLE_NULL ||
        host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
        cls == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    proscenia_vm_method_t m_set = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->find_method(host, cls, "set_normalizedValue", 1u, &m_set) !=
            PROSCENIA_SCRIPT_OK ||
        m_set == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    proscenia_value_t arg{};
    arg.kind = PROSCENIA_VAL_F32;
    arg.as.f32 = std::clamp(normalized_value, 0.0f, 1.0f);
    return host->vtable->invoke_method(host, m_set, obj, 1u, &arg, nullptr, out_err) ==
           PROSCENIA_SCRIPT_OK;
}

const NativeAssetObject* UnityObjectBridge::get_slider_handle_transform(
    proscenia_script_host_t* host, const NativeAssetObject& slider_comp) const {
    if (!host || !host->vtable || !host->vtable->resolve_handle || !host->vtable->get_field_ptr ||
        slider_comp.gc_handle == PROSCENIA_VM_HANDLE_NULL) {
        return nullptr;
    }
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, slider_comp.gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
        obj == PROSCENIA_VM_HANDLE_NULL) {
        return nullptr;
    }
    void* handle_raw = nullptr;
    if (host->vtable->get_field_ptr(host, obj, "m_HandleRect", &handle_raw) != PROSCENIA_SCRIPT_OK ||
        !handle_raw) {
        return nullptr;
    }
    proscenia_value_t v{};
    v.kind = PROSCENIA_VAL_OBJECT;
    v.as.obj = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(handle_raw));
    return find_native(extract_native_ptr(host, v));
}

bool UnityObjectBridge::invoke_pointer_handler(proscenia_script_host_t* host,
                                               const NativeAssetObject* comp,
                                               proscenia_error_buf_t* out_err) {
    if (!host || !host->vtable || !comp || comp->gc_handle == PROSCENIA_VM_HANDLE_NULL ||
        !host->vtable->resolve_handle || !host->vtable->get_object_class ||
        !host->vtable->find_method || !host->vtable->invoke_method) {
        return false;
    }
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, comp->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
        obj == PROSCENIA_VM_HANDLE_NULL ||
        host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
        cls == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    proscenia_vm_object_t ped = PROSCENIA_VM_HANDLE_NULL;
    const auto cls_ped =
        resolve_class(host, "UnityEngine.UI", "UnityEngine.EventSystems", "PointerEventData");
    const auto cls_es =
        resolve_class(host, "UnityEngine.UI", "UnityEngine.EventSystems", "EventSystem");
    proscenia_vm_object_t hit_go_obj = PROSCENIA_VM_HANDLE_NULL;
    if (comp->owner_go && comp->owner_go->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
        (void)host->vtable->resolve_handle(host, comp->owner_go->gc_handle, &hit_go_obj);
    }
    proscenia_vm_object_t ev_sys = PROSCENIA_VM_HANDLE_NULL;
    if (cls_es != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_vm_method_t m_cur = PROSCENIA_VM_HANDLE_NULL;
        proscenia_value_t es_val{};
        char ebuf[128] = {};
        proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
        if (host->vtable->find_method(host, cls_es, "get_current", 0u, &m_cur) ==
                PROSCENIA_SCRIPT_OK &&
            m_cur != PROSCENIA_VM_HANDLE_NULL &&
            host->vtable->invoke_method(host, m_cur, PROSCENIA_VM_HANDLE_NULL, 0u, nullptr, &es_val,
                                        &eb) == PROSCENIA_SCRIPT_OK &&
            es_val.as.obj != PROSCENIA_VM_HANDLE_NULL) {
            ev_sys = es_val.as.obj;
        }
        if (ev_sys != PROSCENIA_VM_HANDLE_NULL && hit_go_obj != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_method_t m_sel = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, cls_es, "SetSelectedGameObject", 1u, &m_sel) ==
                    PROSCENIA_SCRIPT_OK &&
                m_sel != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_value_t sarg{};
                sarg.kind = PROSCENIA_VAL_OBJECT;
                sarg.as.obj = hit_go_obj;
                ebuf[0] = '\0';
                (void)host->vtable->invoke_method(host, m_sel, ev_sys, 1u, &sarg, nullptr, &eb);
            }
        }
    }
    if (cls_ped != PROSCENIA_VM_HANDLE_NULL && host->vtable->create_object) {
        char ebuf[128] = {};
        proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
        if (host->vtable->create_object(host, cls_ped, &ped, &eb) == PROSCENIA_SCRIPT_OK &&
            ped != PROSCENIA_VM_HANDLE_NULL) {
            if (ev_sys != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_method_t m_ctor = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->find_method(host, cls_ped, ".ctor", 1u, &m_ctor) ==
                        PROSCENIA_SCRIPT_OK &&
                    m_ctor != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_value_t carg{};
                    carg.kind = PROSCENIA_VAL_OBJECT;
                    carg.as.obj = ev_sys;
                    ebuf[0] = '\0';
                    (void)host->vtable->invoke_method(host, m_ctor, ped, 1u, &carg, nullptr, &eb);
                }
            }
            if (hit_go_obj != PROSCENIA_VM_HANDLE_NULL) {
                const char* go_setters[4]{"set_pointerPress", "set_rawPointerPress",
                                          "set_pointerEnter", "set_pointerDrag"};
                for (const char* sn : go_setters) {
                    proscenia_vm_method_t ms = PROSCENIA_VM_HANDLE_NULL;
                    if (host->vtable->find_method(host, cls_ped, sn, 1u, &ms) == PROSCENIA_SCRIPT_OK &&
                        ms != PROSCENIA_VM_HANDLE_NULL) {
                        proscenia_value_t garg{};
                        garg.kind = PROSCENIA_VAL_OBJECT;
                        garg.as.obj = hit_go_obj;
                        ebuf[0] = '\0';
                        (void)host->vtable->invoke_method(host, ms, ped, 1u, &garg, nullptr, &eb);
                    }
                }
            }
            proscenia_vm_method_t m_cc = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, cls_ped, "set_clickCount", 1u, &m_cc) ==
                    PROSCENIA_SCRIPT_OK &&
                m_cc != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_value_t iarg{};
                iarg.kind = PROSCENIA_VAL_I32;
                iarg.as.i32 = 1;
                ebuf[0] = '\0';
                (void)host->vtable->invoke_method(host, m_cc, ped, 1u, &iarg, nullptr, &eb);
            }
            proscenia_vm_method_t m_pos = PROSCENIA_VM_HANDLE_NULL;
            proscenia_value_t parg{};
            parg.kind = PROSCENIA_VAL_VEC2;
            parg.as.v2 = {input_.mouse_x, input_.mouse_y};
            if (host->vtable->find_method(host, cls_ped, "set_position", 1u, &m_pos) ==
                    PROSCENIA_SCRIPT_OK &&
                m_pos != PROSCENIA_VM_HANDLE_NULL) {
                ebuf[0] = '\0';
                (void)host->vtable->invoke_method(host, m_pos, ped, 1u, &parg, nullptr, &eb);
            }
            if (host->vtable->find_method(host, cls_ped, "set_pressPosition", 1u, &m_pos) ==
                    PROSCENIA_SCRIPT_OK &&
                m_pos != PROSCENIA_VM_HANDLE_NULL) {
                ebuf[0] = '\0';
                (void)host->vtable->invoke_method(host, m_pos, ped, 1u, &parg, nullptr, &eb);
            }
        }
    }
    proscenia_value_t arg{};
    arg.kind = PROSCENIA_VAL_OBJECT;
    arg.as.obj = ped;
    bool invoked = false;
    const char* handlers[3]{"OnPointerDown", "OnPointerUp", "OnPointerClick"};
    for (const char* hname : handlers) {
        proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, cls, hname, 1u, &m) == PROSCENIA_SCRIPT_OK &&
            m != PROSCENIA_VM_HANDLE_NULL) {
            if (host->vtable->invoke_method(host, m, obj, 1u, &arg, nullptr, out_err) ==
                PROSCENIA_SCRIPT_OK) {
                invoked = true;
            }
        }
    }
    return invoked;
}

std::string UnityObjectBridge::read_live_ui_text(proscenia_script_host_t* host,
                                                 const NativeAssetObject& comp) const {
    if (!host || !host->vtable || comp.gc_handle == PROSCENIA_VM_HANDLE_NULL ||
        !host->vtable->resolve_handle || !host->vtable->get_object_class ||
        !host->vtable->find_method || !host->vtable->invoke_method) {
        return comp.ui_text;
    }
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
        obj == PROSCENIA_VM_HANDLE_NULL) {
        return comp.ui_text;
    }
    proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_method_t m_gt = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
        host->vtable->find_method(host, cls, "get_text", 0u, &m_gt) != PROSCENIA_SCRIPT_OK) {
        return comp.ui_text;
    }
    char ebuf[128] = {};
    proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
    proscenia_value_t tv{};
    if (host->vtable->invoke_method(host, m_gt, obj, 0u, nullptr, &tv, &eb) != PROSCENIA_SCRIPT_OK) {
        return comp.ui_text;
    }
    if (tv.as.obj == PROSCENIA_VM_HANDLE_NULL) return {};
    return read_managed_string_utf8(host, tv.as.obj, 512u);
}

float UnityObjectBridge::read_live_ui_font_size(proscenia_script_host_t* host,
                                                const NativeAssetObject& comp) const {
    if (comp.ui_font_size > 1.0f) return comp.ui_font_size;
    if (host && host->vtable && comp.gc_handle != PROSCENIA_VM_HANDLE_NULL &&
        host->vtable->resolve_handle && host->vtable->get_object_class &&
        host->vtable->find_method && host->vtable->invoke_method) {
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_fs = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
            obj != PROSCENIA_VM_HANDLE_NULL &&
            host->vtable->get_object_class(host, obj, &cls) == PROSCENIA_SCRIPT_OK &&
            host->vtable->find_method(host, cls, "get_fontSize", 0u, &m_fs) == PROSCENIA_SCRIPT_OK) {
            char ebuf[128] = {};
            proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
            proscenia_value_t fv{};
            if (host->vtable->invoke_method(host, m_fs, obj, 0u, nullptr, &fv, &eb) ==
                PROSCENIA_SCRIPT_OK) {
                if (fv.kind == PROSCENIA_VAL_F32 && fv.as.f32 > 1.0f) return fv.as.f32;
                if (fv.kind == PROSCENIA_VAL_I32 && fv.as.i32 > 1) return static_cast<float>(fv.as.i32);
            }
        }
    }
    return 36.0f;
}

int32_t UnityObjectBridge::read_live_ui_alignment(proscenia_script_host_t* host,
                                                  const NativeAssetObject& comp) const {
    if (comp.ui_text_alignment >= 0) return comp.ui_text_alignment;
    if (host && host->vtable && comp.gc_handle != PROSCENIA_VM_HANDLE_NULL &&
        host->vtable->resolve_handle && host->vtable->get_object_class &&
        host->vtable->find_method && host->vtable->invoke_method) {
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_al = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
            obj != PROSCENIA_VM_HANDLE_NULL &&
            host->vtable->get_object_class(host, obj, &cls) == PROSCENIA_SCRIPT_OK &&
            host->vtable->find_method(host, cls, "get_alignment", 0u, &m_al) == PROSCENIA_SCRIPT_OK) {
            char ebuf[128] = {};
            proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
            proscenia_value_t av{};
            if (host->vtable->invoke_method(host, m_al, obj, 0u, nullptr, &av, &eb) ==
                PROSCENIA_SCRIPT_OK) {
                return av.as.i32;
            }
        }
    }
    return -1;
}

Color UnityObjectBridge::read_live_ui_color(proscenia_script_host_t* host,
                                            const NativeAssetObject& comp, bool is_text,
                                            bool is_tmp) const {
    const Color fallback = is_text ? comp.ui_text_color : comp.ui_color;
    if (!host || !host->vtable || !host->vtable->get_field_bytes ||
        !host->vtable->resolve_handle || comp.gc_handle == PROSCENIA_VM_HANDLE_NULL) {
        return fallback;
    }
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
        obj == PROSCENIA_VM_HANDLE_NULL) {
        return fallback;
    }
    Color out = fallback;
    size_t sz = 0;
    const char* fname = (is_text && is_tmp) ? "m_fontColor" : "m_Color";
    if (host->vtable->get_field_bytes(host, obj, fname, &out, sizeof(out), &sz) ==
            PROSCENIA_SCRIPT_OK &&
        sz == sizeof(out)) {
        return out;
    }
    return fallback;
}

const NativeAssetObject* UnityObjectBridge::read_live_ui_font(
    proscenia_script_host_t* host, const NativeAssetObject& comp) const {
    if (host && host->vtable && host->vtable->resolve_handle && host->vtable->get_field_ptr &&
        comp.gc_handle != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
            obj != PROSCENIA_VM_HANDLE_NULL) {
            void* font_raw = nullptr;
            if (comp.ui_is_tmp) {
                (void)host->vtable->get_field_ptr(host, obj, "m_fontAsset", &font_raw);
            }
            if (!font_raw) {
                void* fd_raw = nullptr;
                if (host->vtable->get_field_ptr(host, obj, "m_FontData", &fd_raw) ==
                        PROSCENIA_SCRIPT_OK &&
                    fd_raw) {
                    (void)host->vtable->get_field_ptr(
                        host, static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(fd_raw)),
                        "m_Font", &font_raw);
                }
            }
            if (font_raw) {
                void* cached = nullptr;
                if (host->vtable->get_field_ptr(
                        host,
                        static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(font_raw)),
                        "m_CachedPtr", &cached) == PROSCENIA_SCRIPT_OK &&
                    cached) {
                    if (const auto* nat = find_native(cached)) return nat;
                }
            }
        }
    }
    return comp.ui_font_asset;
}

const NativeAssetObject* UnityObjectBridge::read_live_ui_sprite(
    proscenia_script_host_t* host, const NativeAssetObject& comp) const {
    if (host && host->vtable && host->vtable->resolve_handle && host->vtable->get_field_ptr &&
        comp.gc_handle != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
            obj != PROSCENIA_VM_HANDLE_NULL) {
            void* sp_raw = nullptr;
            (void)host->vtable->get_field_ptr(host, obj, "m_OverrideSprite", &sp_raw);
            if (!sp_raw) {
                (void)host->vtable->get_field_ptr(host, obj, "m_Sprite", &sp_raw);
            }
            if (sp_raw) {
                void* cached = nullptr;
                if (host->vtable->get_field_ptr(
                        host,
                        static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(sp_raw)),
                        "m_CachedPtr", &cached) == PROSCENIA_SCRIPT_OK &&
                    cached) {
                    if (const auto* nat = find_native(cached)) return nat;
                }
            }
        }
    }
    return comp.ui_sprite;
}

const NativeAssetObject* UnityObjectBridge::read_live_ui_texture(
    proscenia_script_host_t* host, const NativeAssetObject& comp) const {
    if (host && host->vtable && host->vtable->resolve_handle && host->vtable->get_field_ptr &&
        comp.gc_handle != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
            obj != PROSCENIA_VM_HANDLE_NULL) {
            void* tex_raw = nullptr;
            if (host->vtable->get_field_ptr(host, obj, "m_Texture", &tex_raw) == PROSCENIA_SCRIPT_OK &&
                tex_raw) {
                void* cached = nullptr;
                if (host->vtable->get_field_ptr(
                        host,
                        static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(tex_raw)),
                        "m_CachedPtr", &cached) == PROSCENIA_SCRIPT_OK &&
                    cached) {
                    if (const auto* nat = find_native(cached)) return nat;
                }
            }
        }
    }
    return comp.ui_texture;
}

Rect UnityObjectBridge::read_live_ui_uv_rect(proscenia_script_host_t* host,
                                             const NativeAssetObject& comp) const {
    if (host && host->vtable && host->vtable->resolve_handle && host->vtable->get_field_bytes &&
        comp.gc_handle != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
            obj != PROSCENIA_VM_HANDLE_NULL) {
            Rect out = comp.ui_uv_rect;
            size_t sz = 0;
            if (host->vtable->get_field_bytes(host, obj, "m_UVRect", &out, sizeof(out), &sz) ==
                    PROSCENIA_SCRIPT_OK &&
                sz == sizeof(out)) {
                return out;
            }
        }
    }
    return comp.ui_uv_rect;
}

bool UnityObjectBridge::read_live_ui_material_st(proscenia_script_host_t* host,
                                                 const NativeAssetObject& comp, Vec2& out_scale,
                                                 Vec2& out_offset) const {
    out_scale = Vec2{1.0f, 1.0f};
    out_offset = Vec2{0.0f, 0.0f};
    if (!host || !host->vtable || !host->vtable->resolve_handle || !host->vtable->get_field_ptr ||
        comp.gc_handle == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    const auto pit = shader_prop_ids_.find("_MainTex");
    if (pit == shader_prop_ids_.end()) return false;
    const int32_t main_tex_id = pit->second;
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
        obj == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    void* mat_raw = nullptr;
    if (host->vtable->get_field_ptr(host, obj, "m_Material", &mat_raw) != PROSCENIA_SCRIPT_OK ||
        !mat_raw) {
        return false;
    }
    void* cached = nullptr;
    if (host->vtable->get_field_ptr(
            host, static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(mat_raw)),
            "m_CachedPtr", &cached) != PROSCENIA_SCRIPT_OK ||
        !cached) {
        return false;
    }
    const auto* mat = find_native(cached);
    if (!mat) return false;
    bool changed = false;
    if (auto sit = material_tex_scales_.find(mat); sit != material_tex_scales_.end()) {
        for (const auto& kv : sit->second) {
            if (kv.first == main_tex_id) {
                out_scale = kv.second;
                changed = true;
                break;
            }
        }
    }
    if (auto oit = material_tex_offsets_.find(mat); oit != material_tex_offsets_.end()) {
        for (const auto& kv : oit->second) {
            if (kv.first == main_tex_id) {
                out_offset = kv.second;
                changed = true;
                break;
            }
        }
    }
    return changed;
}

bool UnityObjectBridge::invoke_behaviour_method(proscenia_script_host_t* host,
                                                const std::string& full_name,
                                                const std::string& method_name,
                                                proscenia_error_buf_t* out_err) {
    if (!host || !host->vtable || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return false;
    }
    for (const auto& up : objects_) {
        const auto* nat = up.get();
        if (!nat || nat->class_id != 114 || nat->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
        if (nat->script_full_name != full_name) continue;
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, nat->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
            obj == PROSCENIA_VM_HANDLE_NULL) {
            continue;
        }
        proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
            cls == PROSCENIA_VM_HANDLE_NULL) {
            continue;
        }
        proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, cls, method_name.c_str(), 0u, &m) == PROSCENIA_SCRIPT_OK &&
            m != PROSCENIA_VM_HANDLE_NULL) {
            return host->vtable->invoke_method(host, m, obj, 0u, nullptr, nullptr, out_err) ==
                   PROSCENIA_SCRIPT_OK;
        }
    }
    return false;
}

int32_t UnityObjectBridge::intern_shader_prop_id(std::string_view name) {
    std::string key = name.empty() ? "<empty>" : std::string(name);
    auto [it, inserted] = shader_prop_ids_.emplace(key, next_shader_prop_id_);
    if (inserted) {
        if (shader_prop_names_.size() < static_cast<size_t>(next_shader_prop_id_)) {
            shader_prop_names_.resize(static_cast<size_t>(next_shader_prop_id_));
        }
        shader_prop_names_[static_cast<size_t>(next_shader_prop_id_ - 1)] = std::move(key);
        ++next_shader_prop_id_;
    }
    return it->second;
}

std::string_view UnityObjectBridge::shader_prop_name(int32_t prop_id) const noexcept {
    if (prop_id <= 0 || static_cast<size_t>(prop_id - 1) >= shader_prop_names_.size()) {
        return {};
    }
    return shader_prop_names_[static_cast<size_t>(prop_id - 1)];
}

std::optional<float> UnityObjectBridge::get_material_float(const NativeAssetObject* mat,
                                                           std::string_view name) const noexcept {
    if (!mat) return std::nullopt;
    const auto pit = shader_prop_ids_.find(std::string(name));
    if (pit == shader_prop_ids_.end()) return std::nullopt;
    const auto mit = material_floats_.find(mat);
    if (mit == material_floats_.end()) return std::nullopt;
    for (const auto& kv : mit->second) {
        if (kv.first == pit->second) return kv.second;
    }
    return std::nullopt;
}

std::optional<Color> UnityObjectBridge::get_material_color(const NativeAssetObject* mat,
                                                           std::string_view name) const noexcept {
    if (!mat) return std::nullopt;
    const auto pit = shader_prop_ids_.find(std::string(name));
    if (pit == shader_prop_ids_.end()) return std::nullopt;
    const auto mit = material_colors_.find(mat);
    if (mit == material_colors_.end()) return std::nullopt;
    for (const auto& kv : mit->second) {
        if (kv.first == pit->second) return kv.second;
    }
    return std::nullopt;
}

const NativeAssetObject* UnityObjectBridge::get_material_texture(
    const NativeAssetObject* mat, std::string_view name) const noexcept {
    if (!mat) return nullptr;
    const auto pit = shader_prop_ids_.find(std::string(name));
    if (pit == shader_prop_ids_.end()) return nullptr;
    const auto mit = material_textures_.find(mat);
    if (mit == material_textures_.end()) return nullptr;
    for (const auto& kv : mit->second) {
        if (kv.first == pit->second) return kv.second;
    }
    return nullptr;
}

const UnityObjectBridge::NativeMeshData* UnityObjectBridge::get_mesh_data(
    const NativeAssetObject* mesh) const noexcept {
    if (!mesh) return nullptr;
    auto it = meshes_.find(mesh);
    return (it != meshes_.end()) ? &it->second : nullptr;
}

const NativeAssetObject* UnityObjectBridge::find_mesh_filter_mesh(
    const NativeAssetObject* go) const noexcept {
    if (!go) return nullptr;
    for (const auto* c : go->components) {
        if (c && c->class_id == 33 && c->mesh_filter_mesh) {
            return c->mesh_filter_mesh;
        }
    }
    return nullptr;
}

const NativeAssetObject* UnityObjectBridge::get_renderer_material(
    const NativeAssetObject* rend) const noexcept {
    if (!rend || rend->renderer_materials.empty()) return nullptr;
    return rend->renderer_materials[0];
}

std::optional<float> UnityObjectBridge::get_renderer_float(const NativeAssetObject* rend,
                                                           std::string_view name) const noexcept {
    if (!rend) return std::nullopt;
    if (auto pit = shader_prop_ids_.find(std::string(name)); pit != shader_prop_ids_.end()) {
        if (auto mit = renderer_mpbs_.find(rend); mit != renderer_mpbs_.end()) {
            for (const auto& kv : mit->second.floats) {
                if (kv.first == pit->second) return kv.second;
            }
        }
    }
    return get_material_float(get_renderer_material(rend), name);
}

std::optional<Color> UnityObjectBridge::get_renderer_color(const NativeAssetObject* rend,
                                                           std::string_view name) const noexcept {
    if (!rend) return std::nullopt;
    if (auto pit = shader_prop_ids_.find(std::string(name)); pit != shader_prop_ids_.end()) {
        if (auto mit = renderer_mpbs_.find(rend); mit != renderer_mpbs_.end()) {
            for (const auto& kv : mit->second.colors) {
                if (kv.first == pit->second) return kv.second;
            }
        }
    }
    return get_material_color(get_renderer_material(rend), name);
}

const NativeAssetObject* UnityObjectBridge::get_renderer_texture(
    const NativeAssetObject* rend, std::string_view name) const noexcept {
    if (!rend) return nullptr;
    if (auto pit = shader_prop_ids_.find(std::string(name)); pit != shader_prop_ids_.end()) {
        if (auto mit = renderer_mpbs_.find(rend); mit != renderer_mpbs_.end()) {
            for (const auto& kv : mit->second.textures) {
                if (kv.first == pit->second) return kv.second;
            }
        }
    }
    return get_material_texture(get_renderer_material(rend), name);
}

NativeAssetObject* UnityObjectBridge::attach_native(proscenia_script_host_t* host,
                                                    proscenia_vm_object_t vm_obj, int32_t class_id,
                                                    std::string name) {
    auto nat = std::make_unique<NativeAssetObject>();
    nat->instance_id = next_instance_id_++;
    nat->class_id = class_id;
    nat->name_utf8 = std::move(name);
    nat->name_utf16 = utf8_to_utf16_basic(nat->name_utf8);
    if (host && host->vtable && host->vtable->set_field_ptr && vm_obj != PROSCENIA_VM_HANDLE_NULL) {
        (void)host->vtable->set_field_ptr(host, vm_obj, "m_CachedPtr", nat.get());
    }
    if (host && host->vtable && host->vtable->retain_handle && vm_obj != PROSCENIA_VM_HANDLE_NULL) {
        (void)host->vtable->retain_handle(host, vm_obj, 0, &nat->gc_handle);
    }
    NativeAssetObject* raw_ptr = nat.get();
    by_ptr_.emplace(raw_ptr, raw_ptr);
    objects_.push_back(std::move(nat));
    return raw_ptr;
}

proscenia_vm_assembly_t UnityObjectBridge::resolve_assembly(proscenia_script_host_t* host,
                                                         const std::string& name) {
    if (!host || !host->vtable || !host->vtable->load_assembly_bytes || name.empty()) {
        return PROSCENIA_VM_HANDLE_NULL;
    }
    if (auto it = assemblies_.find(name); it != assemblies_.end()) {
        return it->second;
    }
    proscenia_vm_assembly_t asm_h = PROSCENIA_VM_HANDLE_NULL;
    char err_buf[256] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    if (host->vtable->load_assembly_bytes(host, name.c_str(), nullptr, 0, &asm_h, &err) !=
        PROSCENIA_SCRIPT_OK) {
        asm_h = PROSCENIA_VM_HANDLE_NULL;
    }
    assemblies_.emplace(name, asm_h);
    return asm_h;
}

proscenia_vm_class_t UnityObjectBridge::resolve_class(proscenia_script_host_t* host,
                                                   const std::string& asm_name,
                                                   const std::string& ns,
                                                   const std::string& cls_name) {
    if (!host || !host->vtable || !host->vtable->find_class || cls_name.empty()) {
        return PROSCENIA_VM_HANDLE_NULL;
    }
    const std::string key = asm_name + "::" + ns + "." + cls_name;
    if (auto it = classes_.find(key); it != classes_.end()) {
        return it->second;
    }
    const auto asm_h = resolve_assembly(host, asm_name);
    proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
    if (asm_h != PROSCENIA_VM_HANDLE_NULL) {
        if (host->vtable->find_class(host, asm_h, ns.c_str(), cls_name.c_str(), &cls) !=
            PROSCENIA_SCRIPT_OK) {
            cls = PROSCENIA_VM_HANDLE_NULL;
        }
    }
    classes_.emplace(key, cls);
    return cls;
}

static bool read_scalar_raw(BinaryReader& r, proscenia_field_kind_t kind, uint32_t scalar_size,
                     uint64_t& out_raw, bool align_after) {
    out_raw = 0;
    const uint32_t sz = (scalar_size == 1 || scalar_size == 2 || scalar_size == 4 ||
                         scalar_size == 8)
                            ? scalar_size
                            : 4u;
    if (kind == PROSCENIA_FIELD_BOOL || sz == 1u) {
        auto b = r.read_u8();
        if (!b) return false;
        out_raw = (kind == PROSCENIA_FIELD_BOOL) ? (b.value() ? 1u : 0u) : b.value();
    } else if (sz == 2u) {
        auto bytes = r.read_bytes(2u);
        if (!bytes) return false;
        const auto s = bytes.value();
        out_raw = (r.byte_order() == ByteOrder::Little)
                      ? static_cast<uint16_t>(s[0] | (s[1] << 8u))
                      : static_cast<uint16_t>((s[0] << 8u) | s[1]);
    } else if (sz == 4u) {
        auto v = r.read_u32();
        if (!v) return false;
        out_raw = v.value();
    } else {
        auto v = r.read_u64();
        if (!v) return false;
        out_raw = v.value();
    }
    if (align_after && sz < 4u) {
        if (!r.align(4u)) return false;
    }
    return true;
}

static bool read_pptr_raw(BinaryReader& r, PPtr& out_pptr) {
    auto fid = r.read_i32();
    auto pid = r.read_i64();
    if (!fid || !pid) return false;
    out_pptr.file_id = fid.value();
    out_pptr.path_id = pid.value();
    return true;
}

void UnityObjectBridge::deserialize_managed_fields(
    proscenia_script_host_t* host, proscenia_vm_object_t target_obj, const ResolvedAssetRef& ref,
    size_t custom_data_offset, const std::string& type_label, proscenia_error_buf_t* out_err,
    NativeAssetObject* owner_nat,
    std::unordered_map<std::string, NativeAssetObject*>* clone_cache) {
    if (!host || !host->vtable || !host->vtable->get_object_class ||
        !host->vtable->get_serializable_fields || !host->vtable->set_field_data ||
        !host->vtable->set_field_list_or_array || !ref.file ||
        custom_data_offset >= ref.payload.size()) {
        return;
    }
    const bool track_ui = owner_nat && (type_label == "UnityEngine.UI.Image" ||
                                        type_label == "UnityEngine.UI.RawImage");
    if (track_ui) {
        owner_nat->ui_has_graphic = true;
        owner_nat->ui_is_raw_image = (type_label == "UnityEngine.UI.RawImage");
    }
    proscenia_vm_class_t root_cls = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->get_object_class(host, target_obj, &root_cls) != PROSCENIA_SCRIPT_OK ||
        root_cls == PROSCENIA_VM_HANDLE_NULL) {
        return;
    }
    const bool track_scaler = owner_nat && (type_label == "UnityEngine.UI.CanvasScaler");
    const bool track_fitter = owner_nat && (type_label == "UnityEngine.UI.ContentSizeFitter");
    const bool track_layout_elem = owner_nat && (type_label == "UnityEngine.UI.LayoutElement");
    const bool track_mask = owner_nat && (type_label == "UnityEngine.UI.Mask");
    const bool track_rect_mask_2d = owner_nat && (type_label == "UnityEngine.UI.RectMask2D");
    const bool track_scroll_rect = owner_nat && (type_label == "UnityEngine.UI.ScrollRect");
    if (track_layout_elem) {
        owner_nat->layout_elem.has_element = true;
    }
    if (track_mask) {
        owner_nat->ui_has_mask = true;
    }
    if (track_rect_mask_2d) {
        owner_nat->ui_has_rect_mask_2d = true;
    }
    const bool track_layout =
        owner_nat && (type_label == "UnityEngine.UI.HorizontalLayoutGroup" ||
                      type_label == "UnityEngine.UI.VerticalLayoutGroup" ||
                      type_label == "UnityEngine.UI.GridLayoutGroup");
    if (track_layout) {
        if (type_label == "UnityEngine.UI.HorizontalLayoutGroup") {
            owner_nat->layout_group.kind = LayoutGroupKind::Horizontal;
        } else if (type_label == "UnityEngine.UI.VerticalLayoutGroup") {
            owner_nat->layout_group.kind = LayoutGroupKind::Vertical;
        } else {
            owner_nat->layout_group.kind = LayoutGroupKind::Grid;
        }
    }
    bool track_text = false;
    if (owner_nat && host->vtable->find_method) {
        proscenia_vm_method_t probe_m = PROSCENIA_VM_HANDLE_NULL;
        if (type_label == "UnityEngine.UI.Button" ||
            (host->vtable->find_method(host, root_cls, "get_onClick", 0u, &probe_m) ==
                 PROSCENIA_SCRIPT_OK &&
             probe_m != PROSCENIA_VM_HANDLE_NULL)) {
            owner_nat->is_button = true;
        }
        probe_m = PROSCENIA_VM_HANDLE_NULL;
        if (type_label == "UnityEngine.UI.Toggle" ||
            (host->vtable->find_method(host, root_cls, "get_isOn", 0u, &probe_m) ==
                 PROSCENIA_SCRIPT_OK &&
             probe_m != PROSCENIA_VM_HANDLE_NULL)) {
            owner_nat->is_toggle = true;
        }
        probe_m = PROSCENIA_VM_HANDLE_NULL;
        if (type_label == "TMPro.TMP_Dropdown" || type_label == "UnityEngine.UI.Dropdown") {
            owner_nat->is_dropdown = true;
        }
        probe_m = PROSCENIA_VM_HANDLE_NULL;
        if (type_label == "UnityEngine.UI.Slider") {
            owner_nat->is_slider = true;
        } else {
            proscenia_vm_method_t m_sn = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, root_cls, "set_normalizedValue", 1u, &m_sn) ==
                    PROSCENIA_SCRIPT_OK &&
                m_sn != PROSCENIA_VM_HANDLE_NULL) {
                owner_nat->is_slider = true;
            }
        }
        if (!owner_nat->is_button && !owner_nat->is_toggle && !owner_nat->is_dropdown &&
            !owner_nat->is_slider) {
            proscenia_vm_method_t m_pd = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_method_t m_pc = PROSCENIA_VM_HANDLE_NULL;
            const bool has_pd =
                (host->vtable->find_method(host, root_cls, "OnPointerDown", 1u, &m_pd) ==
                     PROSCENIA_SCRIPT_OK &&
                 m_pd != PROSCENIA_VM_HANDLE_NULL);
            const bool has_pc =
                (host->vtable->find_method(host, root_cls, "OnPointerClick", 1u, &m_pc) ==
                     PROSCENIA_SCRIPT_OK &&
                 m_pc != PROSCENIA_VM_HANDLE_NULL);
            if (has_pd || has_pc) {
                owner_nat->is_pointer_handler = true;
            }
        }
        probe_m = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, root_cls, "get_text", 0u, &probe_m) ==
                PROSCENIA_SCRIPT_OK &&
            probe_m != PROSCENIA_VM_HANDLE_NULL) {
            track_text = true;
        }
    }

    const bool be = ref.file->file.header.big_endian;
    BinaryReader r(ref.payload.subspan(custom_data_offset),
                   be ? ByteOrder::Big : ByteOrder::Little);
    const size_t total_bytes = r.remaining();
    size_t fields_set = 0;
    std::string stop_reason;

    auto resolve_pptr_nat = [&](const PPtr& pp) -> NativeAssetObject* {
        if (pp.path_id == 0) return nullptr;
        auto target_ref = assets_->resolve_pptr(*ref.file, pp);
        if (!target_ref) return nullptr;
        auto mat = materialize_object(host, target_ref.value(), out_err, 1, clone_cache);
        return (mat && mat.value()) ? mat.value() : nullptr;
    };
    auto resolve_pptr_obj = [&](const PPtr& pp) -> proscenia_vm_object_t {
        NativeAssetObject* mat = resolve_pptr_nat(pp);
        if (!mat || mat->gc_handle == PROSCENIA_VM_HANDLE_NULL || !host->vtable->resolve_handle) {
            return PROSCENIA_VM_HANDLE_NULL;
        }
        proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, mat->gc_handle, &resolved) != PROSCENIA_SCRIPT_OK) {
            return PROSCENIA_VM_HANDLE_NULL;
        }
        return resolved;
    };

    auto invoke_ctor_if_present = [&](proscenia_vm_class_t cls, proscenia_vm_object_t obj) {
        if (!host->vtable->find_method || !host->vtable->invoke_method) return;
        proscenia_vm_method_t ctor = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, cls, ".ctor", 0u, &ctor) == PROSCENIA_SCRIPT_OK &&
            ctor != PROSCENIA_VM_HANDLE_NULL) {
            char cbuf[256] = {};
            proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
            (void)host->vtable->invoke_method(host, ctor, obj, 0u, nullptr, nullptr, &cerr);
        }
    };

    struct PendingRefPatch {
        proscenia_vm_object_t target = PROSCENIA_VM_HANDLE_NULL;
        uint32_t field_id = 0;
        int64_t rid = -1;
    };
    struct PendingListRefPatch {
        proscenia_vm_object_t target = PROSCENIA_VM_HANDLE_NULL;
        uint32_t field_id = 0;
        proscenia_field_kind_t container_kind = PROSCENIA_FIELD_LIST;
        proscenia_vm_class_t elem_class = PROSCENIA_VM_HANDLE_NULL;
        std::vector<int64_t> rids;
    };
    bool saw_serialize_reference = false;
    std::vector<PendingRefPatch> pending_ref_patches;
    std::vector<PendingListRefPatch> pending_list_ref_patches;
    std::vector<proscenia_vm_gc_handle_t> temp_gc_handles;
    struct AfterDeserializeTarget {
        proscenia_vm_method_t method = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
    };
    std::vector<AfterDeserializeTarget> after_deserialize_targets;
    auto maybe_record_after_deserialize = [&](proscenia_vm_class_t c, proscenia_vm_object_t o) {
        if (!c || !o || !host->vtable->find_method || !host->vtable->invoke_method ||
            !host->vtable->retain_handle || !host->vtable->resolve_handle) {
            return;
        }
        proscenia_vm_method_t m_oad = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, c, "OnAfterDeserialize", 0u, &m_oad) ==
                PROSCENIA_SCRIPT_OK &&
            m_oad != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->retain_handle(host, o, 0, &gh) == PROSCENIA_SCRIPT_OK &&
                gh != PROSCENIA_VM_HANDLE_NULL) {
                after_deserialize_targets.push_back({m_oad, gh});
            }
        }
    };
    auto pin_temp_obj = [&](proscenia_vm_object_t o) {
        if (o != PROSCENIA_VM_HANDLE_NULL && host->vtable->retain_handle) {
            proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->retain_handle(host, o, 0, &gh) == PROSCENIA_SCRIPT_OK &&
                gh != PROSCENIA_VM_HANDLE_NULL) {
                temp_gc_handles.push_back(gh);
            }
        }
    };
    struct ScopedGcPin {
        proscenia_script_host_t* host = nullptr;
        proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
        ScopedGcPin(proscenia_script_host_t* h, proscenia_vm_object_t o) : host(h) {
            if (host && host->vtable && host->vtable->retain_handle &&
                o != PROSCENIA_VM_HANDLE_NULL) {
                if (host->vtable->retain_handle(host, o, 0, &gh) != PROSCENIA_SCRIPT_OK) {
                    gh = PROSCENIA_VM_HANDLE_NULL;
                }
            }
        }
        ~ScopedGcPin() {
            if (host && host->vtable && host->vtable->release_handle &&
                gh != PROSCENIA_VM_HANDLE_NULL) {
                host->vtable->release_handle(host, gh);
            }
        }
    };
    struct ScopedGcPinList {
        proscenia_script_host_t* host = nullptr;
        std::vector<proscenia_vm_gc_handle_t> handles;
        explicit ScopedGcPinList(proscenia_script_host_t* h) : host(h) {}
        void pin(proscenia_vm_object_t o) {
            if (host && host->vtable && host->vtable->retain_handle &&
                o != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->retain_handle(host, o, 0, &gh) == PROSCENIA_SCRIPT_OK &&
                    gh != PROSCENIA_VM_HANDLE_NULL) {
                    handles.push_back(gh);
                }
            }
        }
        ~ScopedGcPinList() {
            if (host && host->vtable && host->vtable->release_handle) {
                for (auto gh : handles) {
                    host->vtable->release_handle(host, gh);
                }
            }
        }
    };
    auto release_temp_handles = [&]() {
        if (host->vtable->release_handle) {
            for (auto gh : temp_gc_handles) {
                host->vtable->release_handle(host, gh);
            }
        }
        temp_gc_handles.clear();
    };

    std::function<bool(proscenia_vm_class_t, proscenia_vm_object_t, int)> read_object_fields;
    read_object_fields = [&](proscenia_vm_class_t cls, proscenia_vm_object_t obj, int depth) -> bool {
        if (depth > 16) {
            stop_reason = "depth_limit";
            return false;
        }
        size_t need = 0;
        if (host->vtable->get_serializable_fields(host, cls, nullptr, 0, &need) !=
            PROSCENIA_SCRIPT_OK) {
            stop_reason = "enum_fields_failed";
            return false;
        }
        std::vector<proscenia_field_desc_t> fields(need);
        if (need > 0 && host->vtable->get_serializable_fields(host, cls, fields.data(), need,
                                                              &need) != PROSCENIA_SCRIPT_OK) {
            stop_reason = "enum_fields_failed";
            return false;
        }

        // Unity Color32 has explicit overlapping layout (rgba, r, g, b, a) serialized as 4 packed
        // bytes without per-channel 4-byte alignment.
        if (fields.size() == 4u && fields[0].kind == PROSCENIA_FIELD_U8 &&
            fields[1].kind == PROSCENIA_FIELD_U8 && fields[2].kind == PROSCENIA_FIELD_U8 &&
            fields[3].kind == PROSCENIA_FIELD_U8 && fields[0].name && fields[1].name &&
            fields[2].name && fields[3].name && std::strcmp(fields[0].name, "r") == 0 &&
            std::strcmp(fields[1].name, "g") == 0 && std::strcmp(fields[2].name, "b") == 0 &&
            std::strcmp(fields[3].name, "a") == 0) {
            for (int ci = 0; ci < 4; ++ci) {
                auto cb = r.read_u8();
                if (!cb) {
                    stop_reason = "eof_color32";
                    return false;
                }
                const uint64_t raw_c = cb.value();
                if (host->vtable->set_field_data(host, obj, fields[static_cast<size_t>(ci)].field_id,
                                                 PROSCENIA_FIELD_U8, &raw_c, 1u) == PROSCENIA_SCRIPT_OK) {
                    ++fields_set;
                }
            }
            return true;
        }
        for (const auto& f : fields) {
            if (f.kind == PROSCENIA_FIELD_UNSUPPORTED) {
                stop_reason = std::string("unsupported_field:") + (f.name ? f.name : "?");
                return false;
            }
            if (f.is_serialize_reference != 0u) {
                saw_serialize_reference = true;
                if (f.kind == PROSCENIA_FIELD_ARRAY || f.kind == PROSCENIA_FIELD_LIST) {
                    auto cnt_r = r.read_u32();
                    if (!cnt_r || cnt_r.value() > 100000u) {
                        stop_reason = std::string("bad_serref_count:") + (f.name ? f.name : "?");
                        return false;
                    }
                    std::vector<int64_t> rids;
                    rids.reserve(cnt_r.value());
                    for (uint32_t i = 0; i < cnt_r.value(); ++i) {
                        auto rid_r = r.read_i64();
                        if (!rid_r) {
                            stop_reason = std::string("eof_serref_rid:") + (f.name ? f.name : "?");
                            return false;
                        }
                        rids.push_back(rid_r.value());
                    }
                    pending_list_ref_patches.push_back(
                        {obj, f.field_id, f.kind, f.value_class, std::move(rids)});
                } else {
                    auto rid_r = r.read_i64();
                    if (!rid_r) {
                        stop_reason = std::string("eof_serref_rid:") + (f.name ? f.name : "?");
                        return false;
                    }
                    pending_ref_patches.push_back({obj, f.field_id, rid_r.value()});
                }
                continue;
            }
            if (f.kind == PROSCENIA_FIELD_STRING) {
                auto s_r = r.read_aligned_string();
                if (!s_r) {
                    stop_reason = std::string("eof_string:") + (f.name ? f.name : "?");
                    return false;
                }
                if (track_text && depth == 0 && f.name &&
                    (std::strcmp(f.name, "m_Text") == 0 || std::strcmp(f.name, "m_text") == 0)) {
                    owner_nat->ui_has_text = true;
                    owner_nat->ui_text = s_r.value();
                    if (std::strcmp(f.name, "m_text") == 0) {
                        owner_nat->ui_is_tmp = true;
                    }
                }
                proscenia_utf8_view_t uv{s_r.value().data(), s_r.value().size()};
                if (host->vtable->set_field_data(host, obj, f.field_id, f.kind, &uv, sizeof(uv)) ==
                    PROSCENIA_SCRIPT_OK) {
                    ++fields_set;
                }
            } else if (f.kind == PROSCENIA_FIELD_UNITY_OBJECT) {
                PPtr pp{};
                if (!read_pptr_raw(r, pp)) {
                    stop_reason = std::string("eof_pptr:") + (f.name ? f.name : "?");
                    return false;
                }
                NativeAssetObject* ptr_nat = resolve_pptr_nat(pp);
                if (track_ui && depth == 0 && f.name) {
                    if (std::strcmp(f.name, "m_Sprite") == 0) owner_nat->ui_sprite = ptr_nat;
                    else if (std::strcmp(f.name, "m_Texture") == 0) owner_nat->ui_texture = ptr_nat;
                }
                if (track_text && f.name && ptr_nat &&
                    ((depth == 0 && std::strcmp(f.name, "m_fontAsset") == 0) ||
                     (depth == 1 && std::strcmp(f.name, "m_Font") == 0))) {
                    owner_nat->ui_font_asset = ptr_nat;
                    owner_nat->ui_font_name = ptr_nat->name_utf8;
                }
                if (track_scroll_rect && depth == 0 && f.name && ptr_nat &&
                    std::strcmp(f.name, "m_Viewport") == 0) {
                    // Unity ScrollRect drives its Viewport RectTransform at runtime and commonly
                    // serializes it with zeroed anchors (0,0)-(0,0) and zero sizeDelta.
                    NativeAssetObject* vp_tr =
                        (ptr_nat->class_id == 224) ? ptr_nat : ptr_nat->transform;
                    if (vp_tr && std::fabs(vp_tr->anchor_max.x - vp_tr->anchor_min.x) < 1e-4f &&
                        std::fabs(vp_tr->anchor_max.y - vp_tr->anchor_min.y) < 1e-4f &&
                        std::fabs(vp_tr->size_delta.x) < 1e-4f &&
                        std::fabs(vp_tr->size_delta.y) < 1e-4f) {
                        vp_tr->anchor_min = Vec2{0.0f, 0.0f};
                        vp_tr->anchor_max = Vec2{1.0f, 1.0f};
                    }
                }
                proscenia_vm_object_t ptr_obj = PROSCENIA_VM_HANDLE_NULL;
                if (ptr_nat && ptr_nat->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
                    host->vtable->resolve_handle) {
                    (void)host->vtable->resolve_handle(host, ptr_nat->gc_handle, &ptr_obj);
                }
                if (host->vtable->set_field_data(host, obj, f.field_id, f.kind, &ptr_obj,
                                                 sizeof(ptr_obj)) == PROSCENIA_SCRIPT_OK) {
                    ++fields_set;
                }
            } else if (f.kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE ||
                       f.kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                proscenia_vm_object_t nested = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->create_object(host, f.value_class, &nested, out_err) !=
                        PROSCENIA_SCRIPT_OK ||
                    nested == PROSCENIA_VM_HANDLE_NULL) {
                    stop_reason = std::string("alloc_nested:") + (f.name ? f.name : "?");
                    return false;
                }
                ScopedGcPin nested_pin(host, nested);
                if (f.kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                    invoke_ctor_if_present(f.value_class, nested);
                }
                // Unity RectOffset serializes as 4 int32s (left, right, top, bottom) even though
                // its managed fields are non-serialized (m_Ptr / m_SourceStyle) so sub_need == 0.
                bool handled_rect_offset = false;
                if (f.kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS && host->vtable->find_method &&
                    host->vtable->invoke_method) {
                    size_t sub_need = 0;
                    if (host->vtable->get_serializable_fields(host, f.value_class, nullptr, 0,
                                                              &sub_need) == PROSCENIA_SCRIPT_OK &&
                        sub_need == 0u) {
                        const char* setters[4]{"set_left", "set_right", "set_top", "set_bottom"};
                        proscenia_vm_method_t sm[4]{};
                        bool is_rect_offset = true;
                        for (int si = 0; si < 4; ++si) {
                            if (host->vtable->find_method(host, f.value_class, setters[si], 1u,
                                                          &sm[si]) != PROSCENIA_SCRIPT_OK ||
                                sm[si] == PROSCENIA_VM_HANDLE_NULL) {
                                is_rect_offset = false;
                                break;
                            }
                        }
                        if (is_rect_offset) {
                            auto l = r.read_i32();
                            auto ri = r.read_i32();
                            auto t = r.read_i32();
                            auto b = r.read_i32();
                            if (!l || !ri || !t || !b) {
                                stop_reason =
                                    std::string("eof_rect_offset:") + (f.name ? f.name : "?");
                                return false;
                            }
                            const int32_t vals_i[4]{l.value(), ri.value(), t.value(), b.value()};
                            for (int si = 0; si < 4; ++si) {
                                proscenia_value_t av{};
                                av.kind = PROSCENIA_VAL_I32;
                                av.as.i32 = vals_i[si];
                                char ebuf[128] = {};
                                proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
                                (void)host->vtable->invoke_method(host, sm[si], nested, 1u, &av,
                                                                  nullptr, &eb);
                            }
                            if (track_layout && depth == 0 && f.name &&
                                std::strcmp(f.name, "m_Padding") == 0) {
                                owner_nat->layout_group.padding_left =
                                    static_cast<float>(vals_i[0]);
                                owner_nat->layout_group.padding_right =
                                    static_cast<float>(vals_i[1]);
                                owner_nat->layout_group.padding_top =
                                    static_cast<float>(vals_i[2]);
                                owner_nat->layout_group.padding_bottom =
                                    static_cast<float>(vals_i[3]);
                            }
                            handled_rect_offset = true;
                        }
                    }
                }
                if (f.kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS &&
                    cls_animation_curve_ != PROSCENIA_VM_HANDLE_NULL &&
                    f.value_class == cls_animation_curve_) {
                    NativeAnimCurve parsed{};
                    if (!read_animation_curve_binary(r, parsed, stop_reason)) {
                        return false;
                    }
                    if (!populate_managed_anim_curve(host, nested, std::move(parsed))) {
                        stop_reason = std::string("set_anim_curve:") + (f.name ? f.name : "?");
                        return false;
                    }
                    handled_rect_offset = true;
                }
                const size_t before_pos = r.position();
                if (!handled_rect_offset && !read_object_fields(f.value_class, nested, depth + 1)) {
                    return false;
                }
                if (!handled_rect_offset && f.kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                    maybe_record_after_deserialize(f.value_class, nested);
                }
                const size_t consumed = r.position() - before_pos;
                if (depth == 0 && f.name && consumed == 16u && (track_ui || track_text)) {
                    const size_t abs_off = custom_data_offset + before_pos;
                    if (abs_off + 16u <= ref.payload.size()) {
                        BinaryReader cr(ref.payload.subspan(abs_off, 16u),
                                        be ? ByteOrder::Big : ByteOrder::Little);
                        auto c0 = cr.read_f32();
                        auto c1 = cr.read_f32();
                        auto c2 = cr.read_f32();
                        auto c3 = cr.read_f32();
                        if (c0 && c1 && c2 && c3) {
                            if (std::strcmp(f.name, "m_Color") == 0) {
                                if (track_ui) {
                                    owner_nat->ui_color = Color{c0.value(), c1.value(), c2.value(),
                                                                c3.value()};
                                }
                                if (track_text) {
                                    owner_nat->ui_text_color = Color{c0.value(), c1.value(),
                                                                     c2.value(), c3.value()};
                                }
                            } else if (std::strcmp(f.name, "m_fontColor") == 0 && track_text) {
                                owner_nat->ui_is_tmp = true;
                                owner_nat->ui_text_color = Color{c0.value(), c1.value(), c2.value(),
                                                                 c3.value()};
                            } else if (std::strcmp(f.name, "m_UVRect") == 0 && track_ui) {
                                owner_nat->ui_uv_rect = Rect{c0.value(), c1.value(), c2.value(),
                                                             c3.value()};
                            }
                        }
                    }
                } else if (depth == 0 && f.name && consumed == 8u &&
                           ((track_layout &&
                             owner_nat->layout_group.kind == LayoutGroupKind::Grid) ||
                            track_scaler)) {
                    const size_t abs_off = custom_data_offset + before_pos;
                    if (abs_off + 8u <= ref.payload.size()) {
                        BinaryReader vr(ref.payload.subspan(abs_off, 8u),
                                        be ? ByteOrder::Big : ByteOrder::Little);
                        auto v0 = vr.read_f32();
                        auto v1 = vr.read_f32();
                        if (v0 && v1) {
                            if (track_layout && std::strcmp(f.name, "m_CellSize") == 0) {
                                owner_nat->layout_group.cell_size = Vec2{v0.value(), v1.value()};
                            } else if (track_layout && std::strcmp(f.name, "m_Spacing") == 0) {
                                owner_nat->layout_group.grid_spacing = Vec2{v0.value(), v1.value()};
                            } else if (track_scaler &&
                                       std::strcmp(f.name, "m_ReferenceResolution") == 0 &&
                                       v0.value() > 1.0f && v1.value() > 1.0f) {
                                owner_nat->canvas_ref_resolution = Vec2{v0.value(), v1.value()};
                            }
                        }
                    }
                }
                if (host->vtable->set_field_data(host, obj, f.field_id, f.kind, &nested,
                                                 sizeof(nested)) == PROSCENIA_SCRIPT_OK) {
                    ++fields_set;
                }
            } else if (f.kind == PROSCENIA_FIELD_ARRAY || f.kind == PROSCENIA_FIELD_LIST) {
                if (f.elem_kind == PROSCENIA_FIELD_UNSUPPORTED) {
                    stop_reason = std::string("unsupported_elem:") + (f.name ? f.name : "?");
                    return false;
                }
                auto cnt_r = r.read_u32();
                const size_t max_count =
                    (f.elem_kind == PROSCENIA_FIELD_U8 || f.elem_kind == PROSCENIA_FIELD_I8)
                        ? std::min<size_t>(r.remaining(), 64u * 1024u * 1024u)
                        : std::min<size_t>(r.remaining(), 1000000u);
                if (!cnt_r || static_cast<size_t>(cnt_r.value()) > max_count) {
                    stop_reason = std::string("bad_count:") + (f.name ? f.name : "?");
                    return false;
                }
                const uint32_t count = cnt_r.value();
                std::vector<std::string> str_keep;
                std::vector<proscenia_value_t> vals(count);
                ScopedGcPinList elem_pins(host);
                if (f.elem_kind == PROSCENIA_FIELD_STRING) {
                    str_keep.reserve(count);
                } else if (f.elem_kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE ||
                           f.elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                    elem_pins.handles.reserve(count);
                }
                for (uint32_t i = 0; i < count; ++i) {
                    if (f.elem_kind == PROSCENIA_FIELD_STRING) {
                        auto s_r = r.read_aligned_string();
                        if (!s_r) {
                            stop_reason = std::string("eof_arr_str:") + (f.name ? f.name : "?");
                            return false;
                        }
                        str_keep.push_back(std::move(s_r.value()));
                        vals[i].kind = PROSCENIA_VAL_UTF8_VIEW;
                        vals[i].as.utf8 = {str_keep.back().data(), str_keep.back().size()};
                    } else if (f.elem_kind == PROSCENIA_FIELD_UNITY_OBJECT) {
                        PPtr pp{};
                        if (!read_pptr_raw(r, pp)) {
                            stop_reason = std::string("eof_arr_pptr:") + (f.name ? f.name : "?");
                            return false;
                        }
                        vals[i].kind = PROSCENIA_VAL_OBJECT;
                        vals[i].as.obj = resolve_pptr_obj(pp);
                    } else if (f.elem_kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE ||
                               f.elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                        proscenia_vm_object_t elem_obj = PROSCENIA_VM_HANDLE_NULL;
                        if (host->vtable->create_object(host, f.value_class, &elem_obj, out_err) !=
                                PROSCENIA_SCRIPT_OK ||
                            elem_obj == PROSCENIA_VM_HANDLE_NULL) {
                            stop_reason = std::string("alloc_arr_elem:") + (f.name ? f.name : "?");
                            return false;
                        }
                        elem_pins.pin(elem_obj);
                        if (f.elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                            invoke_ctor_if_present(f.value_class, elem_obj);
                        }
                        if (f.elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS &&
                            cls_animation_curve_ != PROSCENIA_VM_HANDLE_NULL &&
                            f.value_class == cls_animation_curve_) {
                            NativeAnimCurve parsed{};
                            if (!read_animation_curve_binary(r, parsed, stop_reason)) {
                                return false;
                            }
                            if (!populate_managed_anim_curve(host, elem_obj, std::move(parsed))) {
                                stop_reason =
                                    std::string("set_arr_anim_curve:") + (f.name ? f.name : "?");
                                return false;
                            }
                        } else {
                            if (!read_object_fields(f.value_class, elem_obj, depth + 1)) {
                                return false;
                            }
                            if (f.elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                                maybe_record_after_deserialize(f.value_class, elem_obj);
                            }
                        }
                        vals[i].kind = PROSCENIA_VAL_OBJECT;
                        vals[i].as.obj = elem_obj;
                    } else {
                        uint64_t raw = 0;
                        if (!read_scalar_raw(r, f.elem_kind, f.scalar_size, raw, false)) {
                            stop_reason = std::string("eof_arr_scalar:") + (f.name ? f.name : "?");
                            return false;
                        }
                        vals[i].kind = PROSCENIA_VAL_U64;
                        vals[i].as.u64 = raw;
                    }
                }
                if (!r.align(4u)) {
                    stop_reason = std::string("align_arr:") + (f.name ? f.name : "?");
                    return false;
                }
                if (host->vtable->set_field_list_or_array(host, obj, f.field_id, f.kind,
                                                          f.value_class, f.elem_kind, vals.data(),
                                                          vals.size()) == PROSCENIA_SCRIPT_OK) {
                    ++fields_set;
                }
            } else {
                uint64_t raw = 0;
                if (!read_scalar_raw(r, f.kind, f.scalar_size, raw, true)) {
                    stop_reason = std::string("eof_scalar:") + (f.name ? f.name : "?");
                    return false;
                }
                const size_t sz = (f.scalar_size == 1 || f.scalar_size == 2 || f.scalar_size == 4 ||
                                   f.scalar_size == 8)
                                      ? f.scalar_size
                                      : 4u;
                if (owner_nat && f.name) {
                    auto read_f32 = [&]() -> float {
                        const uint32_t bits = static_cast<uint32_t>(raw);
                        float fv = 0.0f;
                        std::memcpy(&fv, &bits, sizeof(fv));
                        return fv;
                    };
                    if (track_layout && depth == 0) {
                        if (std::strcmp(f.name, "m_ChildAlignment") == 0) {
                            owner_nat->layout_group.child_alignment = static_cast<int32_t>(raw);
                        } else if (std::strcmp(f.name, "m_Spacing") == 0) {
                            owner_nat->layout_group.spacing = read_f32();
                        } else if (std::strcmp(f.name, "m_ChildForceExpandWidth") == 0) {
                            owner_nat->layout_group.force_expand_width = (raw != 0);
                        } else if (std::strcmp(f.name, "m_ChildForceExpandHeight") == 0) {
                            owner_nat->layout_group.force_expand_height = (raw != 0);
                        } else if (std::strcmp(f.name, "m_ChildControlWidth") == 0) {
                            owner_nat->layout_group.control_width = (raw != 0);
                        } else if (std::strcmp(f.name, "m_ChildControlHeight") == 0) {
                            owner_nat->layout_group.control_height = (raw != 0);
                        } else if (std::strcmp(f.name, "m_ReverseArrangement") == 0) {
                            owner_nat->layout_group.reverse_arrangement = (raw != 0);
                        } else if (std::strcmp(f.name, "m_Constraint") == 0) {
                            owner_nat->layout_group.constraint = static_cast<int32_t>(raw);
                        } else if (std::strcmp(f.name, "m_ConstraintCount") == 0) {
                            owner_nat->layout_group.constraint_count = static_cast<int32_t>(raw);
                        }
                    }
                    if (track_scaler && depth == 0) {
                        if (std::strcmp(f.name, "m_UiScaleMode") == 0) {
                            owner_nat->canvas_scale_mode = static_cast<int32_t>(raw);
                        } else if (std::strcmp(f.name, "m_MatchWidthOrHeight") == 0) {
                            owner_nat->canvas_match_wh = std::clamp(read_f32(), 0.0f, 1.0f);
                        }
                    }
                    if (track_fitter && depth == 0) {
                        if (std::strcmp(f.name, "m_HorizontalFit") == 0) {
                            owner_nat->content_fit_h = static_cast<int32_t>(raw);
                        } else if (std::strcmp(f.name, "m_VerticalFit") == 0) {
                            owner_nat->content_fit_v = static_cast<int32_t>(raw);
                        }
                    }
                    if (track_layout_elem && depth == 0) {
                        if (std::strcmp(f.name, "m_IgnoreLayout") == 0) {
                            owner_nat->layout_elem.ignore_layout = (raw != 0);
                        } else if (std::strcmp(f.name, "m_MinWidth") == 0) {
                            owner_nat->layout_elem.min_width = read_f32();
                        } else if (std::strcmp(f.name, "m_MinHeight") == 0) {
                            owner_nat->layout_elem.min_height = read_f32();
                        } else if (std::strcmp(f.name, "m_PreferredWidth") == 0) {
                            owner_nat->layout_elem.preferred_width = read_f32();
                        } else if (std::strcmp(f.name, "m_PreferredHeight") == 0) {
                            owner_nat->layout_elem.preferred_height = read_f32();
                        } else if (std::strcmp(f.name, "m_FlexibleWidth") == 0) {
                            owner_nat->layout_elem.flexible_width = read_f32();
                        } else if (std::strcmp(f.name, "m_FlexibleHeight") == 0) {
                            owner_nat->layout_elem.flexible_height = read_f32();
                        }
                    }
                    if (track_ui && depth == 0) {
                        if (std::strcmp(f.name, "m_RaycastTarget") == 0) {
                            owner_nat->ui_raycast_target = (raw != 0);
                        } else if (!owner_nat->ui_is_raw_image) {
                            if (std::strcmp(f.name, "m_Type") == 0) {
                                owner_nat->ui_image_type = static_cast<int32_t>(raw);
                            } else if (std::strcmp(f.name, "m_PreserveAspect") == 0) {
                                owner_nat->ui_preserve_aspect = (raw != 0);
                            } else if (std::strcmp(f.name, "m_FillAmount") == 0) {
                                owner_nat->ui_fill_amount = std::clamp(read_f32(), 0.0f, 1.0f);
                            }
                        }
                    }
                    if (track_mask && depth == 0 && std::strcmp(f.name, "m_ShowMaskGraphic") == 0) {
                        owner_nat->ui_show_mask_graphic = (raw != 0);
                    }
                    if (track_text) {
                        if (depth == 0 && std::strcmp(f.name, "m_fontSize") == 0) {
                            owner_nat->ui_is_tmp = true;
                            owner_nat->ui_font_size = read_f32();
                        } else if (depth == 1 && std::strcmp(f.name, "m_FontSize") == 0) {
                            owner_nat->ui_font_size = static_cast<float>(static_cast<int32_t>(raw));
                        } else if (depth == 0 && std::strcmp(f.name, "m_textAlignment") == 0) {
                            owner_nat->ui_is_tmp = true;
                            const int32_t a = static_cast<int32_t>(raw);
                            if (a != 65535 && a > 0) owner_nat->ui_text_alignment = a;
                        } else if (depth == 0 && std::strcmp(f.name, "m_HorizontalAlignment") == 0) {
                            owner_nat->ui_is_tmp = true;
                            const int32_t h = static_cast<int32_t>(raw);
                            const int32_t prev_v =
                                (owner_nat->ui_text_alignment > 0)
                                    ? (owner_nat->ui_text_alignment & 0xFF00)
                                    : 512;
                            if (h > 0) owner_nat->ui_text_alignment = (prev_v ? prev_v : 512) | h;
                        } else if (depth == 0 && std::strcmp(f.name, "m_VerticalAlignment") == 0) {
                            owner_nat->ui_is_tmp = true;
                            const int32_t v = static_cast<int32_t>(raw);
                            const int32_t prev_h =
                                (owner_nat->ui_text_alignment > 0)
                                    ? (owner_nat->ui_text_alignment & 0x00FF)
                                    : 2;
                            if (v > 0) owner_nat->ui_text_alignment = v | (prev_h ? prev_h : 2);
                        } else if (depth == 1 && std::strcmp(f.name, "m_Alignment") == 0) {
                            owner_nat->ui_text_alignment = static_cast<int32_t>(raw);
                        }
                    }
                }
                if (host->vtable->set_field_data(host, obj, f.field_id, f.kind, &raw, sz) ==
                    PROSCENIA_SCRIPT_OK) {
                    ++fields_set;
                }
            }
        }
        return true;
    };

    bool ok = read_object_fields(root_cls, target_obj, 0);
    if (ok) {
        maybe_record_after_deserialize(root_cls, target_obj);
    }
    if (ok && saw_serialize_reference && r.remaining() >= 8u) {
        auto ver_r = r.read_i32();
        auto cnt_r = r.read_u32();
        if (!ver_r || !cnt_r || (ver_r.value() != 1 && ver_r.value() != 2) ||
            cnt_r.value() > 100000u) {
            ok = false;
            stop_reason = "bad_serref_registry";
        } else {
            const int32_t reg_ver = ver_r.value();
            const uint32_t ref_count = cnt_r.value();
            std::unordered_map<int64_t, proscenia_vm_object_t> rid_map;
            for (uint32_t ri = 0; ri < ref_count && ok; ++ri) {
                int64_t rid = static_cast<int64_t>(ri);
                if (reg_ver == 2) {
                    auto rid_r = r.read_i64();
                    if (!rid_r) {
                        ok = false;
                        stop_reason = "eof_serref_entry_rid";
                        break;
                    }
                    rid = rid_r.value();
                }
                auto cls_name_r = r.read_aligned_string();
                auto ns_r = r.read_aligned_string();
                auto asm_r = r.read_aligned_string();
                if (!cls_name_r || !ns_r || !asm_r) {
                    ok = false;
                    stop_reason = "eof_serref_type";
                    break;
                }
                std::string asm_name = std::move(asm_r.value());
                if (asm_name.size() > 4u && asm_name.ends_with(".dll")) {
                    asm_name.resize(asm_name.size() - 4u);
                }
                if (rid < 0 || cls_name_r.value().empty()) {
                    continue;
                }
                const proscenia_vm_class_t ref_cls =
                    resolve_class(host, asm_name, ns_r.value(), cls_name_r.value());
                if (ref_cls == PROSCENIA_VM_HANDLE_NULL) {
                    ok = false;
                    stop_reason = "serref_class_not_found:" + asm_name + "/" + ns_r.value() + "." +
                                  cls_name_r.value();
                    break;
                }
                proscenia_vm_object_t ref_obj = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->create_object(host, ref_cls, &ref_obj, out_err) !=
                        PROSCENIA_SCRIPT_OK ||
                    ref_obj == PROSCENIA_VM_HANDLE_NULL) {
                    ok = false;
                    stop_reason = "serref_alloc:" + cls_name_r.value();
                    break;
                }
                pin_temp_obj(ref_obj);
                invoke_ctor_if_present(ref_cls, ref_obj);
                if (!read_object_fields(ref_cls, ref_obj, 1)) {
                    ok = false;
                    break;
                }
                maybe_record_after_deserialize(ref_cls, ref_obj);
                rid_map.emplace(rid, ref_obj);
                ++fields_set;
            }
            if (ok) {
                for (const auto& patch : pending_ref_patches) {
                    proscenia_vm_object_t val_obj = PROSCENIA_VM_HANDLE_NULL;
                    if (patch.rid >= 0) {
                        if (auto it = rid_map.find(patch.rid); it != rid_map.end()) {
                            val_obj = it->second;
                        }
                    }
                    if (host->vtable->set_field_data) {
                        (void)host->vtable->set_field_data(host, patch.target, patch.field_id,
                                                           PROSCENIA_FIELD_SERIALIZABLE_CLASS,
                                                           &val_obj, sizeof(val_obj));
                    }
                }
                for (const auto& lpatch : pending_list_ref_patches) {
                    std::vector<proscenia_value_t> vals(lpatch.rids.size());
                    for (size_t i = 0; i < lpatch.rids.size(); ++i) {
                        vals[i].kind = PROSCENIA_VAL_OBJECT;
                        vals[i].as.obj = PROSCENIA_VM_HANDLE_NULL;
                        if (lpatch.rids[i] >= 0) {
                            if (auto it = rid_map.find(lpatch.rids[i]); it != rid_map.end()) {
                                vals[i].as.obj = it->second;
                            }
                        }
                    }
                    if (host->vtable->set_field_list_or_array) {
                        (void)host->vtable->set_field_list_or_array(
                            host, lpatch.target, lpatch.field_id, lpatch.container_kind,
                            lpatch.elem_class, PROSCENIA_FIELD_SERIALIZABLE_CLASS, vals.data(),
                            vals.size());
                    }
                }
            }
        }
    }
    if (ok && !after_deserialize_targets.empty()) {
        for (const auto& t : after_deserialize_targets) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, t.gh, &obj) == PROSCENIA_SCRIPT_OK &&
                obj != PROSCENIA_VM_HANDLE_NULL) {
                char oad_err[256] = {};
                proscenia_error_buf_t eb{oad_err, sizeof(oad_err)};
                if (host->vtable->invoke_method(host, t.method, obj, 0u, nullptr, nullptr, &eb) !=
                    PROSCENIA_SCRIPT_OK) {
                    log_message(LogLevel::Warning,
                                "OnAfterDeserialize warning (" + type_label + "): " + oad_err);
                }
            }
        }
    }
    if (host->vtable->release_handle) {
        for (const auto& t : after_deserialize_targets) {
            host->vtable->release_handle(host, t.gh);
        }
    }
    after_deserialize_targets.clear();
    release_temp_handles();
    const size_t consumed = total_bytes - r.remaining();
    if (!ok || r.remaining() != 0) {
        log_message(LogLevel::Warning,
                    "Deserialize partial " + type_label + " fields=" +
                        std::to_string(fields_set) + " bytes=" + std::to_string(consumed) + "/" +
                        std::to_string(total_bytes) +
                        (stop_reason.empty() ? "" : (" stop=" + stop_reason)));
    } else {
        log_message(LogLevel::Info,
                    "Deserialize ok " + type_label + " fields=" + std::to_string(fields_set) +
                        " (" + std::to_string(consumed) + " bytes)");
    }
}

Result<NativeAssetObject*> UnityObjectBridge::materialize_object(
    proscenia_script_host_t* host, const ResolvedAssetRef& ref, proscenia_error_buf_t* out_err, int depth,
    std::unordered_map<std::string, NativeAssetObject*>* clone_cache) {
    if (!ref.file || !ref.object || !assets_ || !host || !host->vtable) {
        return Result<NativeAssetObject*>::fail(ErrorCode::InvalidArgument,
                                                "Invalid asset ref for materialize_object");
    }
    if (depth > 32) {
        return Result<NativeAssetObject*>::fail(ErrorCode::FormatError,
                                                "Asset hierarchy nesting limit exceeded");
    }
    const bool be = ref.file->file.header.big_endian;
    const int32_t cid = ref.object->class_id;
    bool use_clone_cache = false;
    if (clone_cache) {
        if (cid == 1 || cid == 4 || cid == 20 || cid == 23 || cid == 33 || cid == 224 ||
            cid == 222 || cid == 223 || cid == 225 || cid == 212) {
            use_clone_cache = true;
        } else if (cid == 114) {
            if (auto mb_hdr = decode_mono_behaviour_header(ref.payload, be);
                mb_hdr && mb_hdr.value().game_object.path_id != 0) {
                use_clone_cache = true;
            }
        }
    }
    const std::string asset_key = ref.file->key + "#" + std::to_string(ref.object->path_id);
    if (use_clone_cache) {
        if (auto it = clone_cache->find(asset_key); it != clone_cache->end()) {
            return Result<NativeAssetObject*>::ok(it->second);
        }
    } else if (auto it = by_asset_key_.find(asset_key); it != by_asset_key_.end()) {
        return Result<NativeAssetObject*>::ok(it->second);
    }

    auto register_asset = [&](NativeAssetObject* nat) {
        nat->file_key = ref.file->key;
        nat->path_id = ref.object->path_id;
        if (use_clone_cache) {
            clone_cache->emplace(asset_key, nat);
        } else {
            by_asset_key_.emplace(asset_key, nat);
        }
        return Result<NativeAssetObject*>::ok(nat);
    };

    if (cid == 49 && cls_text_asset_ != PROSCENIA_VM_HANDLE_NULL) {
        auto ta_r = decode_text_asset(ref.payload, be);
        if (!ta_r) {
            return Result<NativeAssetObject*>::fail(ta_r.error().code, ta_r.error().message);
        }
        proscenia_vm_object_t vm_obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->create_object(host, cls_text_asset_, &vm_obj, out_err) !=
            PROSCENIA_SCRIPT_OK) {
            return Result<NativeAssetObject*>::fail(ErrorCode::ScriptError,
                                                    "Failed to allocate TextAsset");
        }
        NativeAssetObject* nat = attach_native(host, vm_obj, cid, ta_r.value().name);
        nat->text_bytes = std::move(ta_r.value().script);
        return register_asset(nat);
    }

    if (cid == 1 && cls_game_object_ != PROSCENIA_VM_HANDLE_NULL) {
        auto go_r = decode_game_object(ref.payload, be);
        if (!go_r) {
            return Result<NativeAssetObject*>::fail(go_r.error().code, go_r.error().message);
        }
        proscenia_vm_object_t vm_obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->create_object(host, cls_game_object_, &vm_obj, out_err) !=
            PROSCENIA_SCRIPT_OK) {
            return Result<NativeAssetObject*>::fail(ErrorCode::ScriptError,
                                                    "Failed to allocate GameObject");
        }
        NativeAssetObject* nat = attach_native(host, vm_obj, cid, go_r.value().name);
        nat->active_self = go_r.value().is_active;
        nat->layer = go_r.value().layer;
        nat->tag = go_r.value().tag;
        nat->is_prefab_template = !is_scene_file_key(ref.file->key);
        // Register before recursing into components so back-pointers (Component.gameObject) hit cache.
        (void)register_asset(nat);

        for (const auto& comp_pptr : go_r.value().components) {
            if (comp_pptr.path_id == 0) continue;
            auto comp_ref_r = assets_->resolve_pptr(*ref.file, comp_pptr);
            if (!comp_ref_r) continue;
            auto comp_nat_r =
                materialize_object(host, comp_ref_r.value(), out_err, depth + 1, clone_cache);
            if (!comp_nat_r || !comp_nat_r.value()) continue;
            NativeAssetObject* comp_nat = comp_nat_r.value();
            if (!comp_nat->owner_go) comp_nat->owner_go = nat;
            if (!nat->transform && (comp_nat->class_id == 4 || comp_nat->class_id == 224)) {
                nat->transform = comp_nat;
            }
            comp_nat->is_prefab_template = nat->is_prefab_template;
            nat->components.push_back(comp_nat);
        }
        return Result<NativeAssetObject*>::ok(nat);
    }

    if ((cid == 4 || cid == 224) && cls_transform_ != PROSCENIA_VM_HANDLE_NULL) {
        TransformAsset tr{};
        RectTransformAsset rtr_meta{};
        bool has_rtr = false;
        if (cid == 4) {
            auto tr_r = decode_transform(ref.payload, be);
            if (!tr_r) {
                return Result<NativeAssetObject*>::fail(tr_r.error().code, tr_r.error().message);
            }
            tr = std::move(tr_r.value());
        } else {
            auto rtr_r = decode_rect_transform(ref.payload, be);
            if (!rtr_r) {
                return Result<NativeAssetObject*>::fail(rtr_r.error().code, rtr_r.error().message);
            }
            rtr_meta = std::move(rtr_r.value());
            tr = rtr_meta.transform;
            has_rtr = true;
        }
        const proscenia_vm_class_t cls =
            (cid == 224 && cls_rect_transform_ != PROSCENIA_VM_HANDLE_NULL) ? cls_rect_transform_
                                                                         : cls_transform_;
        proscenia_vm_object_t vm_obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->create_object(host, cls, &vm_obj, out_err) != PROSCENIA_SCRIPT_OK) {
            return Result<NativeAssetObject*>::fail(ErrorCode::ScriptError,
                                                    "Failed to allocate Transform");
        }
        NativeAssetObject* nat = attach_native(host, vm_obj, cid, {});
        nat->local_position = tr.local_position;
        nat->local_rotation = tr.local_rotation;
        nat->local_scale = tr.local_scale;
        if (has_rtr) {
            nat->anchor_min = rtr_meta.anchor_min;
            nat->anchor_max = rtr_meta.anchor_max;
            nat->anchored_position = rtr_meta.anchored_position;
            nat->size_delta = rtr_meta.size_delta;
            nat->pivot = rtr_meta.pivot;
        }
        (void)register_asset(nat);

        if (tr.game_object.path_id != 0) {
            if (auto go_ref = assets_->resolve_pptr(*ref.file, tr.game_object); go_ref) {
                if (auto go_nat = materialize_object(host, go_ref.value(), out_err, depth + 1,
                                                     clone_cache);
                    go_nat) {
                    nat->owner_go = go_nat.value();
                    nat->name_utf8 = go_nat.value()->name_utf8;
                    nat->name_utf16 = go_nat.value()->name_utf16;
                    if (!go_nat.value()->transform) go_nat.value()->transform = nat;
                }
            }
        }
        for (const auto& ch_pptr : tr.children) {
            if (ch_pptr.path_id == 0) continue;
            if (auto ch_ref = assets_->resolve_pptr(*ref.file, ch_pptr); ch_ref) {
                if (auto ch_nat = materialize_object(host, ch_ref.value(), out_err, depth + 1,
                                                     clone_cache);
                    ch_nat) {
                    ch_nat.value()->parent = nat;
                    nat->children.push_back(ch_nat.value());
                }
            }
        }
        return Result<NativeAssetObject*>::ok(nat);
    }

    if (cid == 114) {
        auto mb_r = decode_mono_behaviour_header(ref.payload, be);
        if (!mb_r) {
            return Result<NativeAssetObject*>::fail(mb_r.error().code, mb_r.error().message);
        }
        auto ms_r = assets_->resolve_mono_script(*ref.file, mb_r.value().script);
        if (!ms_r) {
            return Result<NativeAssetObject*>::fail(ms_r.error().code, ms_r.error().message);
        }
        const auto& ms = ms_r.value();
        const std::string asm_name =
            ms.assembly_name.empty() ? std::string("Assembly-CSharp") : ms.assembly_name;
        const auto cls = resolve_class(host, asm_name, ms.namespace_name, ms.class_name);
        if (cls == PROSCENIA_VM_HANDLE_NULL) {
            return Result<NativeAssetObject*>::fail(
                ErrorCode::NotFound, "Managed class not found: " + ms.namespace_name + "." +
                                         ms.class_name + " [" + asm_name + "]");
        }
        proscenia_vm_object_t vm_obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->create_object(host, cls, &vm_obj, out_err) != PROSCENIA_SCRIPT_OK) {
            return Result<NativeAssetObject*>::fail(ErrorCode::ScriptError,
                                                    "Failed to allocate script object");
        }
        // Run parameterless .ctor so inline field initializers execute on ScriptableObject /
        // MonoBehaviour subclasses.
        if (host->vtable->find_method && host->vtable->invoke_method) {
            proscenia_vm_method_t ctor = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, cls, ".ctor", 0u, &ctor) == PROSCENIA_SCRIPT_OK &&
                ctor != PROSCENIA_VM_HANDLE_NULL) {
                char ctor_err[512] = {};
                proscenia_error_buf_t cerr{ctor_err, sizeof(ctor_err)};
                if (host->vtable->invoke_method(host, ctor, vm_obj, 0u, nullptr, nullptr, &cerr) !=
                    PROSCENIA_SCRIPT_OK) {
                    log_message(LogLevel::Warning,
                                "Script .ctor warning for " + ms.class_name + ": " + ctor_err);
                }
            }
        }
        std::string obj_name = mb_r.value().name.empty() ? ms.name : mb_r.value().name;
        NativeAssetObject* nat = attach_native(host, vm_obj, cid, std::move(obj_name));
        nat->enabled = mb_r.value().enabled;
        nat->execution_order = ms.execution_order;
        nat->script_full_name =
            ms.namespace_name.empty() ? ms.class_name : (ms.namespace_name + "." + ms.class_name);
        (void)register_asset(nat);
        if (mb_r.value().custom_data_offset < ref.payload.size()) {
            deserialize_managed_fields(host, vm_obj, ref, mb_r.value().custom_data_offset,
                                       nat->script_full_name, out_err, nat, clone_cache);
        }
        if (mb_r.value().game_object.path_id != 0) {
            if (auto go_ref = assets_->resolve_pptr(*ref.file, mb_r.value().game_object); go_ref) {
                if (auto go_nat = materialize_object(host, go_ref.value(), out_err, depth + 1,
                                                     clone_cache);
                    go_nat) {
                    nat->owner_go = go_nat.value();
                    nat->is_prefab_template = go_nat.value()->is_prefab_template;
                    if (nat->name_utf8.empty()) {
                        nat->name_utf8 = go_nat.value()->name_utf8;
                        nat->name_utf16 = go_nat.value()->name_utf16;
                    }
                }
            }
        }
        return Result<NativeAssetObject*>::ok(nat);
    }

    proscenia_vm_class_t fallback_cls = PROSCENIA_VM_HANDLE_NULL;
    if (cid == 20) fallback_cls = cls_camera_;
    else if (cid == 223) fallback_cls = cls_canvas_;
    else if (cid == 225) fallback_cls = cls_canvas_group_;
    else if (cid == 222) fallback_cls = cls_canvas_renderer_;
    else if (cid == 241) fallback_cls = cls_audio_mixer_;
    else if (cid == 243) fallback_cls = cls_audio_mixer_group_;
    else if (cid == 83) fallback_cls = cls_audio_clip_;
    else if (cid == 82) fallback_cls = cls_audio_source_;
    else if (cid == 81) fallback_cls = cls_audio_listener_;
    else if (cid == 28) fallback_cls = cls_texture2d_;
    else if (cid == 84) {
        fallback_cls =
            resolve_class(host, "UnityEngine.CoreModule", "UnityEngine", "RenderTexture");
    }
    else if (cid == 328) {
        fallback_cls =
            resolve_class(host, "UnityEngine.VideoModule", "UnityEngine.Video", "VideoPlayer");
    }
    else if (cid == 329) {
        fallback_cls =
            resolve_class(host, "UnityEngine.VideoModule", "UnityEngine.Video", "VideoClip");
    }
    else if (cid == 213) fallback_cls = cls_sprite_;
    else if (cid == 212) fallback_cls = cls_sprite_renderer_;
    else if (cid == 23) fallback_cls = cls_mesh_renderer_;
    else if (cid == 33) fallback_cls = cls_mesh_filter_;
    else if (cid == 43) fallback_cls = cls_mesh_;
    else if (cid == 21) fallback_cls = cls_material_;
    else if (cid == 48) fallback_cls = cls_shader_;
    else if (cid == 128) fallback_cls = cls_font_;
    else if (cid == 95 && cls_animator_ != PROSCENIA_VM_HANDLE_NULL) fallback_cls = cls_animator_;
    else if (cid == 91 && cls_runtime_anim_ctrl_ != PROSCENIA_VM_HANDLE_NULL) {
        fallback_cls = cls_runtime_anim_ctrl_;
    } else if (cid == 74 && cls_animation_clip_ != PROSCENIA_VM_HANDLE_NULL) {
        fallback_cls = cls_animation_clip_;
    } else fallback_cls = cls_component_;

    if (fallback_cls != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_vm_object_t vm_obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->create_object(host, fallback_cls, &vm_obj, out_err) == PROSCENIA_SCRIPT_OK) {
            NativeAssetObject* nat = attach_native(host, vm_obj, cid, {});
            if (cid == 21) {
                if (auto mat_r = decode_material(ref.payload, ref.file->file.unity_version, be);
                    mat_r) {
                    const auto& mat = mat_r.value();
                    nat->name_utf8 = mat.name;
                    nat->name_utf16 = utf8_to_utf16_basic(mat.name);
                    auto& slots = material_textures_[nat];
                    for (const auto& te : mat.tex_envs) {
                        if (te.texture.path_id == 0) continue;
                        if (auto tref = assets_->resolve_pptr(*ref.file, te.texture); tref) {
                            if (auto tnat = materialize_object(host, tref.value(), out_err,
                                                               depth + 1, clone_cache);
                                tnat && tnat.value()) {
                                const int32_t pid = intern_shader_prop_id(te.name);
                                slots.emplace_back(pid, tnat.value());
                            }
                        }
                    }
                }
            } else if (cid == 83) {
                if (auto am_r = decode_audio_clip_meta(ref.payload, be); am_r) {
                    const auto& am = am_r.value();
                    nat->name_utf8 = am.name;
                    nat->name_utf16 = utf8_to_utf16_basic(am.name);
                    nat->audio_length = am.length_seconds;
                    nat->audio_channels = am.channels;
                    nat->audio_frequency = am.frequency;
                    nat->audio_samples =
                        (am.frequency > 0 && am.length_seconds > 0.0f)
                            ? static_cast<int32_t>(
                                  std::llround(static_cast<double>(am.frequency) *
                                               static_cast<double>(am.length_seconds)))
                            : 0;
                }
            } else if (cid == 84) {
                BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                if (auto nm = r.read_aligned_string(); nm) {
                    nat->name_utf8 = nm.value();
                    nat->name_utf16 = utf8_to_utf16_basic(nm.value());
                }
                nat->rt_width = 1280;
                nat->rt_height = 720;
            } else if (cid == 28) {
                if (auto tm_r = decode_texture2d_meta(ref.payload, ref.file->file.unity_version, be);
                    tm_r) {
                    const auto& tm = tm_r.value();
                    nat->name_utf8 = tm.name;
                    nat->name_utf16 = utf8_to_utf16_basic(tm.name);
                    nat->rt_width = tm.width;
                    nat->rt_height = tm.height;
                }
            } else if (cid == 213) {
                if (auto sp_r = decode_sprite(ref.payload, be); sp_r) {
                    const auto& sp = sp_r.value();
                    nat->name_utf8 = sp.name;
                    nat->name_utf16 = utf8_to_utf16_basic(sp.name);
                    nat->sprite_rect = sp.rect;
                    nat->sprite_border = sp.border;
                    nat->sprite_pivot = sp.pivot;
                    nat->sprite_pixels_to_units =
                        sp.pixels_to_units > 0.0f ? sp.pixels_to_units : 100.0f;
                    if (sp.texture.path_id != 0) {
                        if (auto tref = assets_->resolve_pptr(*ref.file, sp.texture);
                            tref && tref.value().file && tref.value().object &&
                            tref.value().object->class_id == 28) {
                            nat->sprite_tex_file_key = tref.value().file->key;
                            nat->sprite_tex_path_id = tref.value().object->path_id;
                            if (auto tm_r = decode_texture2d_meta(
                                    tref.value().payload, tref.value().file->file.unity_version,
                                    tref.value().file->file.header.big_endian);
                                tm_r) {
                                nat->sprite_tex_w =
                                    static_cast<uint32_t>(std::max(0, tm_r.value().width));
                                nat->sprite_tex_h =
                                    static_cast<uint32_t>(std::max(0, tm_r.value().height));
                            }
                            if (auto tnat = materialize_object(host, tref.value(), out_err,
                                                               depth + 1);
                                tnat && tnat.value()) {
                                nat->sprite_texture = tnat.value();
                            }
                        }
                    }
                }
            } else if (cid == 225) {
                if (auto cg_r = decode_canvas_group(ref.payload, be); cg_r) {
                    const auto& cg = cg_r.value();
                    nat->enabled = cg.enabled;
                    nat->canvas_alpha = cg.alpha;
                    nat->canvas_interactable = cg.interactable;
                    nat->canvas_blocks_raycasts = cg.blocks_raycasts;
                    nat->canvas_ignore_parent_groups = cg.ignore_parent_groups;
                }
            } else if (cid == 23 || cid == 33) {
                BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                auto fid_r = r.read_i32();
                auto pid_r = r.read_i64();
                if (fid_r && pid_r && pid_r.value() != 0) {
                    const PPtr go_pptr{fid_r.value(), pid_r.value()};
                    if (auto go_ref = assets_->resolve_pptr(*ref.file, go_pptr); go_ref) {
                        if (auto go_nat = materialize_object(host, go_ref.value(), out_err,
                                                               depth + 1, clone_cache);
                            go_nat && go_nat.value()) {
                            nat->owner_go = go_nat.value();
                        }
                    }
                }
                if (cid == 33) {
                    auto mfid_r = r.read_i32();
                    auto mpid_r = r.read_i64();
                    if (mfid_r && mpid_r && mpid_r.value() != 0) {
                        const PPtr mesh_pptr{mfid_r.value(), mpid_r.value()};
                        if (auto m_ref = assets_->resolve_pptr(*ref.file, mesh_pptr); m_ref) {
                            if (auto m_nat = materialize_object(host, m_ref.value(), out_err,
                                                                depth + 1, clone_cache);
                                m_nat && m_nat.value()) {
                                nat->mesh_filter_mesh = m_nat.value();
                            }
                        }
                    }
                }
            } else if (cid == 20) {
                if (auto cm_r = decode_camera(ref.payload, ref.file->file.unity_version, be);
                    cm_r) {
                    const auto& cm = cm_r.value();
                    nat->enabled = cm.enabled;
                    nat->cam_clear_flags = static_cast<int32_t>(cm.clear_flags);
                    nat->cam_bg_color = cm.background_color;
                    nat->cam_rect = cm.normalized_viewport;
                    nat->cam_near = cm.near_clip;
                    nat->cam_far = cm.far_clip;
                    nat->cam_fov = cm.field_of_view;
                    nat->cam_ortho = cm.orthographic;
                    nat->cam_ortho_size = cm.orthographic_size;
                    nat->cam_depth = cm.depth;
                    nat->cam_culling_mask = static_cast<int32_t>(cm.culling_mask);
                    if (cm.target_texture.path_id != 0) {
                        if (auto rt_ref = assets_->resolve_pptr(*ref.file, cm.target_texture);
                            rt_ref) {
                            if (auto rt_nat = materialize_object(host, rt_ref.value(), out_err,
                                                                   depth + 1, clone_cache);
                                rt_nat && rt_nat.value()) {
                                nat->cam_target_texture = rt_nat.value();
                            }
                        }
                    }
                    if (cm.game_object.path_id != 0) {
                        if (auto go_ref = assets_->resolve_pptr(*ref.file, cm.game_object);
                            go_ref) {
                            if (auto go_nat = materialize_object(host, go_ref.value(), out_err,
                                                                   depth + 1, clone_cache);
                                go_nat && go_nat.value()) {
                                nat->owner_go = go_nat.value();
                            }
                        }
                    }
                }
            } else if (cid == 223) {
                if (auto cv_r = decode_canvas(ref.payload, ref.file->file.unity_version, be);
                    cv_r) {
                    const auto& cv = cv_r.value();
                    nat->enabled = cv.enabled;
                    nat->canvas_render_mode = cv.render_mode;
                    nat->canvas_plane_distance = cv.plane_distance;
                    nat->canvas_override_sorting = cv.override_sorting;
                    nat->canvas_sorting_layer_id = cv.sorting_layer_id;
                    nat->canvas_sorting_order = static_cast<int32_t>(cv.sorting_order);
                    if (cv.camera.path_id != 0) {
                        if (auto cam_ref = assets_->resolve_pptr(*ref.file, cv.camera); cam_ref) {
                            if (auto cam_nat = materialize_object(host, cam_ref.value(), out_err,
                                                                  depth + 1, clone_cache);
                                cam_nat && cam_nat.value()) {
                                nat->canvas_world_camera = cam_nat.value();
                            }
                        }
                    }
                }
            } else if (cid == 212) {
                if (auto sr_r = decode_sprite_renderer(ref.payload, ref.file->file.unity_version,
                                                       be);
                    sr_r) {
                    const auto& sr = sr_r.value();
                    nat->enabled = sr.enabled;
                    nat->renderer_enabled = sr.enabled;
                    nat->sorting_layer_id = sr.sorting_layer_id;
                    nat->sorting_order = static_cast<int32_t>(sr.sorting_order);
                    nat->sr_color = sr.color;
                    nat->sr_flip_x = sr.flip_x;
                    nat->sr_flip_y = sr.flip_y;
                    if (sr.game_object.path_id != 0) {
                        if (auto go_ref = assets_->resolve_pptr(*ref.file, sr.game_object);
                            go_ref) {
                            if (auto go_nat = materialize_object(host, go_ref.value(), out_err,
                                                                   depth + 1, clone_cache);
                                go_nat && go_nat.value()) {
                                nat->owner_go = go_nat.value();
                            }
                        }
                    }
                    if (sr.sprite.path_id != 0) {
                        if (auto sp_ref = assets_->resolve_pptr(*ref.file, sr.sprite); sp_ref) {
                            if (auto sp_nat =
                                    materialize_object(host, sp_ref.value(), out_err, depth + 1);
                                sp_nat && sp_nat.value()) {
                                nat->sr_sprite = sp_nat.value();
                            }
                        }
                    }
                }
            } else if (cid == 74) {
                BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                NativeAnimClipData clip{};
                if (auto nm = r.read_aligned_string(); nm) {
                    nat->name_utf8 = nm.value();
                    nat->name_utf16 = utf8_to_utf16_basic(nm.value());
                }
                if (auto leg = r.read_u8(); leg) clip.legacy = (leg.value() != 0);
                (void)r.read_u8(); // m_Compressed
                (void)r.read_u8(); // m_UseHighQualityCurve
                (void)r.align(4u);
                bool hdr_ok = true;
                for (int ci = 0; ci < 7; ++ci) {
                    auto cnt = r.read_u32();
                    if (!cnt || cnt.value() != 0u) {
                        hdr_ok = false;
                        break;
                    }
                }
                if (hdr_ok) {
                    if (auto sr_r = r.read_f32(); sr_r && sr_r.value() > 0.0f) {
                        clip.sample_rate = sr_r.value();
                    }
                }
                // Parse m_Events at the exact end of AnimationClip payload.
                const size_t total = ref.payload.size();
                auto try_parse_events = [&](size_t start_off, std::vector<NativeAnimEvent>& out) {
                    if (start_off + 4u > total) return false;
                    BinaryReader er(ref.payload.subspan(start_off),
                                    be ? ByteOrder::Big : ByteOrder::Little);
                    auto cnt_r = er.read_u32();
                    if (!cnt_r || cnt_r.value() > 256u) return false;
                    std::vector<NativeAnimEvent> evs;
                    evs.reserve(cnt_r.value());
                    for (uint32_t ei = 0; ei < cnt_r.value(); ++ei) {
                        NativeAnimEvent ev{};
                        auto t = er.read_f32();
                        auto fn = er.read_aligned_string();
                        auto ds = er.read_aligned_string();
                        PPtr op{};
                        if (!t || !fn || !ds || !read_pptr_raw(er, op)) return false;
                        auto fp = er.read_f32();
                        auto ip = er.read_i32();
                        auto mo = er.read_i32();
                        if (!fp || !ip || !mo) return false;
                        if (!std::isfinite(t.value()) || t.value() < -1.0f || t.value() > 10000.0f) {
                            return false;
                        }
                        if (fn.value().empty() || fn.value().size() > 128u ||
                            (mo.value() != 0 && mo.value() != 1)) {
                            return false;
                        }
                        for (char ch : fn.value()) {
                            const auto uch = static_cast<unsigned char>(ch);
                            if (uch < 32u || uch > 126u) return false;
                        }
                        ev.time = t.value();
                        ev.function_name = std::move(fn.value());
                        ev.string_param = std::move(ds.value());
                        ev.float_param = fp.value();
                        ev.int_param = ip.value();
                        ev.msg_options = mo.value();
                        evs.push_back(std::move(ev));
                    }
                    if (er.remaining() != 0u) return false;
                    out = std::move(evs);
                    return true;
                };
                if (total >= 4u) {
                    const size_t min_start = total > 16384u ? (total - 16384u) : 0u;
                    for (size_t off = total - 4u; off >= min_start; off -= 4u) {
                        std::vector<NativeAnimEvent> evs;
                        if (try_parse_events(off, evs)) {
                            // Verify count == 0 only when the preceding field makes sense, or
                            // accept any non-empty validated m_Events array.
                            if (!evs.empty() || off == total - 4u) {
                                clip.events = std::move(evs);
                                break;
                            }
                        }
                        if (off < 4u) break;
                    }
                }
                anim_clips_[nat] = std::move(clip);
            } else if (cid == 91) {
                BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                if (auto nm = r.read_aligned_string(); nm) {
                    nat->name_utf8 = nm.value();
                    nat->name_utf16 = utf8_to_utf16_basic(nm.value());
                }
                NativeAnimControllerData ctrl{};
                const auto read_u32_at = [&](size_t off, uint32_t& out_v) -> bool {
                    if (off + 4u > ref.payload.size()) return false;
                    BinaryReader tr(ref.payload.subspan(off, 4u),
                                    be ? ByteOrder::Big : ByteOrder::Little);
                    auto v = tr.read_u32();
                    if (!v) return false;
                    out_v = v.value();
                    return true;
                };
                const auto read_pptr_at = [&](size_t off, PPtr& out_pp) -> bool {
                    if (off + 12u > ref.payload.size()) return false;
                    BinaryReader tr(ref.payload.subspan(off, 12u),
                                    be ? ByteOrder::Big : ByteOrder::Little);
                    return read_pptr_raw(tr, out_pp);
                };
                // Register early so self-referential lookups stay safe.
                (void)register_asset(nat);
                const size_t sz = ref.payload.size();
                if (sz >= 20u) {
                    // Unity 2018+ AnimatorController tail:
                    // m_AnimationClips, m_StateMachineBehaviourVectorDescription (ranges, indices),
                    // m_StateMachineBehaviours, m_MultiThreadedStateMachine (u32 0/1).
                    const size_t end_after_mt = sz - 4u;
                    uint32_t mt_flag = 0;
                    if (read_u32_at(end_after_mt, mt_flag) && (mt_flag == 0u || mt_flag == 1u)) {
                        // Validate all 4 trailing vectors jointly so upper 32-bit zero words of
                        // 64-bit path_ids cannot be mistaken for zero-length arrays.
                        std::vector<PPtr> smb_pptrs;
                        std::vector<PPtr> clip_pptrs;
                        bool tail_ok = false;
                        for (uint32_t smb_cnt = 1u; smb_cnt <= 64u && !tail_ok; ++smb_cnt) {
                            const size_t smb_need = 4u + static_cast<size_t>(smb_cnt) * 12u;
                            if (smb_need > end_after_mt) break;
                            const size_t smb_off = end_after_mt - smb_need;
                            uint32_t stored_smb = 0;
                            if (!read_u32_at(smb_off, stored_smb) || stored_smb != smb_cnt) {
                                continue;
                            }
                            std::vector<PPtr> tmp_smb;
                            tmp_smb.reserve(smb_cnt);
                            bool smb_ok = true;
                            for (uint32_t i = 0; i < smb_cnt; ++i) {
                                PPtr pp{};
                                if (!read_pptr_at(smb_off + 4u + i * 12u, pp)) {
                                    smb_ok = false;
                                    break;
                                }
                                if (pp.path_id == 0) {
                                    smb_ok = false;
                                    break;
                                }
                                auto rr = assets_->resolve_pptr(*ref.file, pp);
                                if (!rr || !rr.value().object ||
                                    rr.value().object->class_id != 114) {
                                    smb_ok = false;
                                    break;
                                }
                                tmp_smb.push_back(pp);
                            }
                            if (!smb_ok) continue;

                            for (uint32_t idx_cnt = 1u; idx_cnt <= 4096u && !tail_ok; ++idx_cnt) {
                                const size_t idx_need = 4u + static_cast<size_t>(idx_cnt) * 4u;
                                if (idx_need > smb_off) break;
                                const size_t idx_off = smb_off - idx_need;
                                uint32_t stored_idx = 0;
                                if (!read_u32_at(idx_off, stored_idx) || stored_idx != idx_cnt) {
                                    continue;
                                }
                                bool idx_ok = true;
                                for (uint32_t i = 0; i < idx_cnt; ++i) {
                                    uint32_t iv = 0;
                                    if (!read_u32_at(idx_off + 4u + i * 4u, iv) || iv >= smb_cnt) {
                                        idx_ok = false;
                                        break;
                                    }
                                }
                                if (!idx_ok) continue;

                                for (uint32_t rng_cnt = 1u; rng_cnt <= 4096u && !tail_ok; ++rng_cnt) {
                                    const size_t rng_need = 4u + static_cast<size_t>(rng_cnt) * 16u;
                                    if (rng_need > idx_off) break;
                                    const size_t rng_off = idx_off - rng_need;
                                    uint32_t stored_rng = 0;
                                    if (!read_u32_at(rng_off, stored_rng) || stored_rng != rng_cnt) {
                                        continue;
                                    }
                                    bool rng_ok = true;
                                    for (uint32_t i = 0; i < rng_cnt; ++i) {
                                        uint32_t s_idx = 0, s_cnt = 0;
                                        if (!read_u32_at(rng_off + 4u + i * 16u + 8u, s_idx) ||
                                            !read_u32_at(rng_off + 4u + i * 16u + 12u, s_cnt) ||
                                            s_cnt == 0u ||
                                            static_cast<uint64_t>(s_idx) + s_cnt > idx_cnt) {
                                            rng_ok = false;
                                            break;
                                        }
                                    }
                                    if (!rng_ok) continue;

                                    for (uint32_t clip_cnt = 1u; clip_cnt <= 4096u; ++clip_cnt) {
                                        const size_t clip_need =
                                            4u + static_cast<size_t>(clip_cnt) * 12u;
                                        if (clip_need > rng_off) break;
                                        const size_t clip_off = rng_off - clip_need;
                                        uint32_t stored_clip = 0;
                                        if (!read_u32_at(clip_off, stored_clip) ||
                                            stored_clip != clip_cnt) {
                                            continue;
                                        }
                                        std::vector<PPtr> tmp_clips;
                                        tmp_clips.reserve(clip_cnt);
                                        bool clips_ok = true;
                                        for (uint32_t i = 0; i < clip_cnt; ++i) {
                                            PPtr pp{};
                                            if (!read_pptr_at(clip_off + 4u + i * 12u, pp)) {
                                                clips_ok = false;
                                                break;
                                            }
                                            if (pp.path_id != 0) {
                                                auto rr = assets_->resolve_pptr(*ref.file, pp);
                                                if (!rr || !rr.value().object ||
                                                    rr.value().object->class_id != 74) {
                                                    clips_ok = false;
                                                    break;
                                                }
                                            }
                                            tmp_clips.push_back(pp);
                                        }
                                        if (clips_ok) {
                                            smb_pptrs = std::move(tmp_smb);
                                            clip_pptrs = std::move(tmp_clips);
                                            tail_ok = true;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                        if (tail_ok) {
                            for (const auto& cpp : clip_pptrs) {
                                NativeAssetObject* cnat = nullptr;
                                if (cpp.path_id != 0) {
                                    if (auto cr = assets_->resolve_pptr(*ref.file, cpp); cr) {
                                        if (auto cm = materialize_object(host, cr.value(), out_err,
                                                                         depth + 1);
                                            cm && cm.value()) {
                                            cnat = cm.value();
                                        }
                                    }
                                }
                                ctrl.clips.push_back(cnat);
                            }
                            for (const auto& spp : smb_pptrs) {
                                if (spp.path_id == 0) continue;
                                if (auto sr_ref = assets_->resolve_pptr(*ref.file, spp); sr_ref) {
                                    if (auto sm = materialize_object(host, sr_ref.value(), out_err,
                                                                     depth + 1);
                                        sm && sm.value()) {
                                        ctrl.behaviours.push_back(sm.value());
                                    }
                                }
                            }
                        }
                    }
                }
                anim_controllers_[nat] = std::move(ctrl);
                return Result<NativeAssetObject*>::ok(nat);
            } else if (cid == 95) {
                BinaryReader r(ref.payload, be ? ByteOrder::Big : ByteOrder::Little);
                PPtr go_pp{}, avatar_pp{}, ctrl_pp{};
                (void)read_pptr_raw(r, go_pp);
                if (auto en = r.read_u8(); en) nat->enabled = (en.value() != 0);
                (void)r.align(4u);
                (void)read_pptr_raw(r, avatar_pp);
                (void)read_pptr_raw(r, ctrl_pp);
                (void)register_asset(nat);
                if (go_pp.path_id != 0) {
                    if (auto go_ref = assets_->resolve_pptr(*ref.file, go_pp); go_ref) {
                        if (auto go_nat = materialize_object(host, go_ref.value(), out_err,
                                                             depth + 1, clone_cache);
                            go_nat && go_nat.value()) {
                            nat->owner_go = go_nat.value();
                            nat->name_utf8 = go_nat.value()->name_utf8;
                            nat->name_utf16 = go_nat.value()->name_utf16;
                        }
                    }
                }
                NativeAnimatorState ast{};
                if (ctrl_pp.path_id != 0) {
                    if (auto c_ref = assets_->resolve_pptr(*ref.file, ctrl_pp); c_ref) {
                        if (auto c_nat =
                                materialize_object(host, c_ref.value(), out_err, depth + 1);
                            c_nat && c_nat.value()) {
                            ast.controller = c_nat.value();
                            if (auto cit = anim_controllers_.find(c_nat.value());
                                cit != anim_controllers_.end()) {
                                ast.cur_state_index = cit->second.default_state_index;
                            }
                        }
                    }
                }
                ast.layer_weights.push_back(1.0f);
                animators_[nat] = std::move(ast);
                return Result<NativeAssetObject*>::ok(nat);
            }
            return register_asset(nat);
        }
    }

    return Result<NativeAssetObject*>::fail(
        ErrorCode::Unsupported, "Unmaterialized class_id=" + std::to_string(cid));
}

NativeAssetObject* UnityObjectBridge::clone_hierarchy(proscenia_script_host_t* host,
                                                      NativeAssetObject* src,
                                                      NativeAssetObject* new_parent_tr,
                                                      proscenia_error_buf_t* out_err) {
    if (!host || !host->vtable || !assets_ || !src) return src;
    const bool want_transform = (src->class_id == 4 || src->class_id == 224);
    NativeAssetObject* src_go = (src->class_id == 1) ? src : src->owner_go;
    if (!src_go || src_go->file_key.empty() || src_go->path_id == 0) return src;

    auto sf_r = assets_->load_file(src_go->file_key);
    if (!sf_r || !sf_r.value()) return src;
    auto ref_r = assets_->find_object(*sf_r.value(), src_go->path_id);
    if (!ref_r) return src;

    std::unordered_map<std::string, NativeAssetObject*> clone_cache;
    auto cloned_r = materialize_object(host, ref_r.value(), out_err, 0, &clone_cache);
    if (!cloned_r || !cloned_r.value()) return src;
    NativeAssetObject* cloned_go = cloned_r.value();
    mark_hierarchy_prefab(cloned_go, false);

    // Copy runtime-added components (e.g. Canvas / CanvasGroup / GraphicRaycaster / DropdownItem
    // added by TMP_Dropdown.SetupTemplate) across the cloned subtree, remapping any UnityEngine
    // Object field references pointing inside the original subtree onto their cloned counterparts.
    std::unordered_map<const NativeAssetObject*, NativeAssetObject*> orig_to_clone;
    if (host->vtable->resolve_handle && host->vtable->get_object_class &&
        host->vtable->create_object) {
        std::vector<std::pair<proscenia_vm_object_t, proscenia_vm_object_t>> copied_pairs;
        std::unordered_set<NativeAssetObject*> visited;
        auto copy_runtime_comps = [&](auto&& fn, const NativeAssetObject* orig_go) -> void {
            if (!orig_go || !visited.insert(const_cast<NativeAssetObject*>(orig_go)).second) {
                return;
            }
            if (!orig_go->file_key.empty() && orig_go->path_id != 0) {
                const std::string key =
                    orig_go->file_key + "#" + std::to_string(orig_go->path_id);
                if (auto it = clone_cache.find(key); it != clone_cache.end() && it->second) {
                    NativeAssetObject* dst_go = it->second;
                    orig_to_clone.emplace(orig_go, dst_go);
                    if (orig_go->transform && dst_go->transform) {
                        orig_to_clone.emplace(orig_go->transform, dst_go->transform);
                    }
                    // Map serialized components by asset identity first so references stay exact
                    // even when cloning a previously cloned object.
                    for (const auto* sc : orig_go->components) {
                        if (!sc || sc->file_key.empty() || sc->path_id == 0) continue;
                        for (auto* dc : dst_go->components) {
                            if (dc && dc->file_key == sc->file_key && dc->path_id == sc->path_id) {
                                orig_to_clone.emplace(sc, dc);
                                break;
                            }
                        }
                    }
                    for (const auto* sc : orig_go->components) {
                        if (!sc || !sc->file_key.empty() || sc->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                            continue;
                        }
                        proscenia_vm_object_t s_obj = PROSCENIA_VM_HANDLE_NULL;
                        proscenia_vm_class_t s_cls = PROSCENIA_VM_HANDLE_NULL;
                        proscenia_vm_object_t c_obj = PROSCENIA_VM_HANDLE_NULL;
                        if (host->vtable->resolve_handle(host, sc->gc_handle, &s_obj) !=
                                PROSCENIA_SCRIPT_OK ||
                            s_obj == PROSCENIA_VM_HANDLE_NULL ||
                            host->vtable->get_object_class(host, s_obj, &s_cls) !=
                                PROSCENIA_SCRIPT_OK ||
                            s_cls == PROSCENIA_VM_HANDLE_NULL ||
                            host->vtable->create_object(host, s_cls, &c_obj, out_err) !=
                                PROSCENIA_SCRIPT_OK ||
                            c_obj == PROSCENIA_VM_HANDLE_NULL) {
                            continue;
                        }
                        NativeAssetObject* cc =
                            attach_native(host, c_obj, sc->class_id, dst_go->name_utf8);
                        cc->owner_go = dst_go;
                        cc->enabled = sc->enabled;
                        cc->canvas_sorting_order = sc->canvas_sorting_order;
                        cc->canvas_sorting_layer_id = sc->canvas_sorting_layer_id;
                        cc->canvas_override_sorting = sc->canvas_override_sorting;
                        cc->canvas_alpha = sc->canvas_alpha;
                        cc->canvas_interactable = sc->canvas_interactable;
                        cc->canvas_blocks_raycasts = sc->canvas_blocks_raycasts;
                        cc->mesh_filter_mesh = sc->mesh_filter_mesh;
                        cc->renderer_materials = sc->renderer_materials;
                        cc->renderer_enabled = sc->renderer_enabled;
                        cc->sorting_layer_id = sc->sorting_layer_id;
                        cc->sorting_order = sc->sorting_order;
                        cc->sr_sprite = sc->sr_sprite;
                        cc->sr_color = sc->sr_color;
                        cc->sr_flip_x = sc->sr_flip_x;
                        cc->sr_flip_y = sc->sr_flip_y;
                        dst_go->components.push_back(cc);
                        orig_to_clone.emplace(sc, cc);
                        copied_pairs.emplace_back(s_obj, c_obj);
                    }
                }
            }
            if (orig_go->transform) {
                for (const auto* ch : orig_go->transform->children) {
                    if (ch && ch->owner_go) fn(fn, ch->owner_go);
                }
            }
        };
        copy_runtime_comps(copy_runtime_comps, src_go);

        if (host->vtable->get_serializable_fields && host->vtable->get_field_ptr &&
            host->vtable->set_field_data) {
            for (const auto& [s_obj, c_obj] : copied_pairs) {
                proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->get_object_class(host, s_obj, &cls) != PROSCENIA_SCRIPT_OK ||
                    cls == PROSCENIA_VM_HANDLE_NULL) {
                    continue;
                }
                size_t cnt = 0;
                if (host->vtable->get_serializable_fields(host, cls, nullptr, 0, &cnt) !=
                        PROSCENIA_SCRIPT_OK ||
                    cnt == 0) {
                    continue;
                }
                std::vector<proscenia_field_desc_t> flds(cnt);
                if (host->vtable->get_serializable_fields(host, cls, flds.data(), cnt, &cnt) !=
                    PROSCENIA_SCRIPT_OK) {
                    continue;
                }
                for (const auto& f : flds) {
                    if (f.kind != PROSCENIA_FIELD_UNITY_OBJECT || !f.name) continue;
                    void* ref_raw = nullptr;
                    if (host->vtable->get_field_ptr(host, s_obj, f.name, &ref_raw) !=
                            PROSCENIA_SCRIPT_OK ||
                        !ref_raw) {
                        continue;
                    }
                    proscenia_vm_object_t ref_obj =
                        static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(ref_raw));
                    void* cached = nullptr;
                    if (host->vtable->get_field_ptr(host, ref_obj, "m_CachedPtr", &cached) ==
                            PROSCENIA_SCRIPT_OK &&
                        cached) {
                        if (const auto* orig_ref = find_native(cached)) {
                            if (auto mit = orig_to_clone.find(orig_ref);
                                mit != orig_to_clone.end() && mit->second &&
                                mit->second->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                                proscenia_vm_object_t mapped = PROSCENIA_VM_HANDLE_NULL;
                                if (host->vtable->resolve_handle(host, mit->second->gc_handle,
                                                                 &mapped) == PROSCENIA_SCRIPT_OK) {
                                    ref_obj = mapped;
                                }
                            }
                        }
                    }
                    (void)host->vtable->set_field_data(host, c_obj, f.field_id, f.kind, &ref_obj,
                                                       sizeof(ref_obj));
                }
            }
        }
    }

    if (new_parent_tr && cloned_go->transform && cloned_go->transform != new_parent_tr) {
        cloned_go->transform->parent = new_parent_tr;
        new_parent_tr->children.push_back(cloned_go->transform);
    }
    awaken_hierarchy_immediate(host, cloned_go);
    if (src->class_id != 1) {
        if (auto mit = orig_to_clone.find(src); mit != orig_to_clone.end() && mit->second) {
            return mit->second;
        }
    }
    if (want_transform && cloned_go->transform) return cloned_go->transform;
    return cloned_go;
}

Result<void> UnityObjectBridge::register_icalls(proscenia_script_host_t* host,
                                                AssetDatabase* assets,
                                                proscenia_vm_assembly_t core_module_assembly) {
    if (!host || !host->vtable || !host->vtable->register_icall || !assets) {
        return Result<void>::fail(ErrorCode::InvalidArgument,
                                  "Invalid arguments to UnityObjectBridge::register_icalls");
    }
    assets_ = assets;
    core_module_ = core_module_assembly;

    data_path_utf16_ = utf8_to_utf16_basic(assets_->data_dir());
    streaming_assets_path_utf16_ =
        utf8_to_utf16_basic(assets_->data_dir() + "/StreamingAssets");
    const std::string tmp_base =
        (std::filesystem::temp_directory_path() / "proscenia_runtime").string();
    std::error_code ec;
    std::filesystem::create_directories(tmp_base + "/persistent/Saves", ec);
    std::filesystem::create_directories(tmp_base + "/cache", ec);
    persistent_data_path_utf16_ = utf8_to_utf16_basic(tmp_base + "/persistent");
    temp_cache_path_utf16_ = utf8_to_utf16_basic(tmp_base + "/cache");

    if (core_module_ != PROSCENIA_VM_HANDLE_NULL && host->vtable->find_class) {
        assemblies_.emplace("UnityEngine.CoreModule", core_module_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "TextAsset",
                                       &cls_text_asset_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "GameObject",
                                       &cls_game_object_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Transform",
                                       &cls_transform_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "RectTransform",
                                       &cls_rect_transform_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Component",
                                       &cls_component_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Camera", &cls_camera_);
        cls_canvas_ = resolve_class(host, "UnityEngine.UIModule", "UnityEngine", "Canvas");
        cls_canvas_group_ =
            resolve_class(host, "UnityEngine.UIModule", "UnityEngine", "CanvasGroup");
        cls_canvas_renderer_ =
            resolve_class(host, "UnityEngine.UIModule", "UnityEngine", "CanvasRenderer");
        cls_audio_mixer_ =
            resolve_class(host, "UnityEngine.AudioModule", "UnityEngine.Audio", "AudioMixer");
        cls_audio_mixer_group_ = resolve_class(host, "UnityEngine.AudioModule",
                                               "UnityEngine.Audio", "AudioMixerGroup");
        cls_audio_clip_ =
            resolve_class(host, "UnityEngine.AudioModule", "UnityEngine", "AudioClip");
        cls_audio_source_ =
            resolve_class(host, "UnityEngine.AudioModule", "UnityEngine", "AudioSource");
        cls_audio_listener_ =
            resolve_class(host, "UnityEngine.AudioModule", "UnityEngine", "AudioListener");
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Texture2D",
                                       &cls_texture2d_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Sprite", &cls_sprite_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "SpriteRenderer",
                                       &cls_sprite_renderer_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Mesh", &cls_mesh_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "MeshFilter",
                                       &cls_mesh_filter_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "MeshRenderer",
                                       &cls_mesh_renderer_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Material",
                                       &cls_material_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Shader",
                                       &cls_shader_);
        cls_font_ = resolve_class(host, "UnityEngine.TextRenderingModule", "UnityEngine", "Font");
        cls_animation_curve_ =
            resolve_class(host, "UnityEngine.CoreModule", "UnityEngine", "AnimationCurve");
        cls_player_loop_internal_ = resolve_class(host, "UnityEngine.CoreModule",
                                                  "UnityEngine.LowLevel",
                                                  "PlayerLoopSystemInternal");
        cls_animator_ =
            resolve_class(host, "UnityEngine.AnimationModule", "UnityEngine", "Animator");
        cls_runtime_anim_ctrl_ = resolve_class(host, "UnityEngine.AnimationModule", "UnityEngine",
                                               "RuntimeAnimatorController");
        cls_animation_clip_ =
            resolve_class(host, "UnityEngine.AnimationModule", "UnityEngine", "AnimationClip");
        cls_animation_event_ =
            resolve_class(host, "UnityEngine.AnimationModule", "UnityEngine", "AnimationEvent");
        cls_anim_clip_info_ =
            resolve_class(host, "UnityEngine.AnimationModule", "UnityEngine", "AnimatorClipInfo");
        cls_anim_state_info_ =
            resolve_class(host, "UnityEngine.AnimationModule", "UnityEngine", "AnimatorStateInfo");
    }

    auto obj_offset = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                         proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = static_cast<int32_t>(offsetof(NativeAssetObject, instance_id));
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto obj_main_thread = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto obj_set_name = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2) return PROSCENIA_SCRIPT_OK;
        auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!nat) return PROSCENIA_SCRIPT_OK;
        // Per Unity Object.name docs, setting/getting name on a Component operates on its GameObject.
        if (nat->class_id != 1 && nat->owner_go) {
            nat = nat->owner_go;
        }
        if (argv[1].kind == PROSCENIA_VAL_UTF8_VIEW && argv[1].as.utf8.data) {
            nat->name_utf8.assign(argv[1].as.utf8.data, argv[1].as.utf8.length);
            nat->name_utf16 = utf8_to_utf16_basic(nat->name_utf8);
            return PROSCENIA_SCRIPT_OK;
        }
        if (argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) return PROSCENIA_SCRIPT_OK;
        const auto* span = static_cast<const ManagedSpanWrapper*>(argv[1].as.ptr);
        nat->name_utf16.clear();
        nat->name_utf8.clear();
        if (span->begin && span->length > 0) {
            const auto* u16 = static_cast<const char16_t*>(span->begin);
            nat->name_utf16.assign(u16, u16 + static_cast<size_t>(span->length));
            for (char16_t ch : nat->name_utf16) {
                nat->name_utf8.push_back(ch < 0x80u ? static_cast<char>(ch) : '?');
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto obj_get_name_str = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        std::u16string name;
        if (self && argc >= 1) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                const NativeAssetObject* src =
                    (nat->class_id != 1 && nat->owner_go) ? nat->owner_go : nat;
                name = src->name_utf16;
            }
        }
        return return_managed_u16_str(h, name, out_res, out_err);
    };
    auto obj_get_name = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2 || argv[0].kind != PROSCENIA_VAL_PTR || argv[1].kind != PROSCENIA_VAL_PTR ||
            !argv[1].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* span = static_cast<ManagedSpanWrapper*>(argv[1].as.ptr);
        if (const auto* nat = self->find_native(argv[0].as.ptr)) {
            const NativeAssetObject* src =
                (nat->class_id != 1 && nat->owner_go) ? nat->owner_go : nat;
            span->begin = src->name_utf16.data();
            span->length = static_cast<int32_t>(src->name_utf16.size());
        } else {
            span->begin = nullptr;
            span->length = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto text_get_bytes = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR) {
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_OBJECT;
                out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* nat = self->find_native(argv[0].as.ptr);
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            auto* wrap = static_cast<BlittableArrayWrapper*>(argv[1].as.ptr);
            if (nat) {
                wrap->data = nat->text_bytes.empty() ? nullptr
                                                     : const_cast<uint8_t*>(nat->text_bytes.data());
                wrap->size = static_cast<int32_t>(nat->text_bytes.size());
                wrap->update_flags = nat->text_bytes.empty() ? 0 : 1;
            } else {
                wrap->data = nullptr;
                wrap->size = 0;
                wrap->update_flags = 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            if (nat && h && h->vtable && h->vtable->create_byte_array) {
                proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_byte_array(h, nat->text_bytes.data(),
                                                 nat->text_bytes.size(), &arr,
                                                 out_err) == PROSCENIA_SCRIPT_OK) {
                    out_res->as.obj = arr;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto text_data_ptr = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!out_res) return PROSCENIA_SCRIPT_OK;
        out_res->kind = PROSCENIA_VAL_PTR;
        out_res->as.ptr = nullptr;
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR) {
            if (const auto* nat = self->find_native(argv[0].as.ptr)) {
                out_res->as.ptr = const_cast<uint8_t*>(nat->text_bytes.data());
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto text_data_size = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!out_res) return PROSCENIA_SCRIPT_OK;
        out_res->kind = PROSCENIA_VAL_U64;
        out_res->as.u64 = 0u;
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR) {
            if (const auto* nat = self->find_native(argv[0].as.ptr)) {
                out_res->as.u64 = nat->text_bytes.size();
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto resources_load = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !self->assets_ || argc < 1 || argv[0].kind != PROSCENIA_VAL_UTF8_VIEW ||
            !argv[0].as.utf8.data) {
            return PROSCENIA_SCRIPT_OK;
        }
        const std::string key =
            to_lower_ascii(std::string_view(argv[0].as.utf8.data, argv[0].as.utf8.length));
        const proscenia_vm_object_t req_type =
            (argc >= 2 && argv[1].kind == PROSCENIA_VAL_OBJECT) ? argv[1].as.obj
                                                             : PROSCENIA_VM_HANDLE_NULL;

        auto match_object = [&](const NativeAssetObject* root) -> proscenia_vm_object_t {
            if (!root || !h->vtable->resolve_handle) return PROSCENIA_VM_HANDLE_NULL;
            auto matches = [&](const NativeAssetObject* cand) -> proscenia_vm_object_t {
                if (!cand || cand->gc_handle == PROSCENIA_VM_HANDLE_NULL) return PROSCENIA_VM_HANDLE_NULL;
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, cand->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
                    obj == PROSCENIA_VM_HANDLE_NULL) {
                    return PROSCENIA_VM_HANDLE_NULL;
                }
                if (req_type == PROSCENIA_VM_HANDLE_NULL || !h->vtable->is_instance_of_type) {
                    return obj;
                }
                int32_t ok = 0;
                if (h->vtable->is_instance_of_type(h, obj, req_type, &ok) == PROSCENIA_SCRIPT_OK &&
                    ok) {
                    return obj;
                }
                return PROSCENIA_VM_HANDLE_NULL;
            };

            if (const auto direct = matches(root); direct != PROSCENIA_VM_HANDLE_NULL) {
                return direct;
            }
            // Match Unity Resources.Load(path, typeof(T)) semantics: when the asset is a GameObject
            // prefab and T is a Component type, return the first assignable component.
            if (root->class_id == 1) {
                for (const auto* comp : root->components) {
                    if (const auto hit = matches(comp); hit != PROSCENIA_VM_HANDLE_NULL) {
                        return hit;
                    }
                }
            }
            return PROSCENIA_VM_HANDLE_NULL;
        };

        if (auto it = self->by_resource_key_.find(key); it != self->by_resource_key_.end()) {
            if (out_res) {
                out_res->as.obj = match_object(it->second);
            }
            return PROSCENIA_SCRIPT_OK;
        }

        auto ref_r = self->assets_->load_resource(key);
        if (!ref_r) {
            log_message(LogLevel::Warning, "Resources.Load miss: " + key);
            return PROSCENIA_SCRIPT_OK;
        }
        const auto& ref = ref_r.value();
        auto mat_r = self->materialize_object(h, ref, out_err, 0);
        if (!mat_r || !mat_r.value()) {
            log_message(LogLevel::Warning,
                        "Resources.Load unmaterialized class_id=" +
                            std::to_string(ref.object->class_id) + " key=" + key +
                            (mat_r ? "" : (" (" + mat_r.error().message + ")")));
            return PROSCENIA_SCRIPT_OK;
        }
        NativeAssetObject* nat = mat_r.value();
        self->by_resource_key_.emplace(key, nat);
        const proscenia_vm_object_t matched = match_object(nat);
        log_message(LogLevel::Info,
                    "Resources.Load ok: " + key + " class_id=" + std::to_string(nat->class_id) +
                        " name=" + nat->name_utf8 +
                        (nat->class_id == 49
                             ? (" (" + std::to_string(nat->text_bytes.size()) + " bytes)")
                             : nat->class_id == 1
                                   ? (" (comps=" + std::to_string(nat->components.size()) +
                                      ", matched=" + (matched ? "1" : "0") + ")")
                                   : ""));
        if (out_res) {
            out_res->as.obj = matched;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto json_from_internal = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!h || argc < 3 || argv[0].kind != PROSCENIA_VAL_UTF8_VIEW || !argv[0].as.utf8.data) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_object_t target =
            (argv[1].kind == PROSCENIA_VAL_OBJECT) ? argv[1].as.obj : PROSCENIA_VM_HANDLE_NULL;
        if (target == PROSCENIA_VM_HANDLE_NULL && argv[2].kind == PROSCENIA_VAL_OBJECT &&
            argv[2].as.obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->create_object_from_type) {
            const auto st =
                h->vtable->create_object_from_type(h, argv[2].as.obj, &target, out_err);
            if (st != PROSCENIA_SCRIPT_OK) {
                return st;
            }
        }
        if (target != PROSCENIA_VM_HANDLE_NULL) {
            const std::string_view json(argv[0].as.utf8.data, argv[0].as.utf8.length);
            SimpleJsonPopulator pop(json, h, target);
            (void)pop.populate_object(out_err);
            log_message(LogLevel::Info, "JsonUtility.FromJsonInternal ok (" +
                                            std::to_string(json.size()) + " bytes)");
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = target;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto json_to_internal = [](void*, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        static const char16_t kEmptyObj[] = u"{}";
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[2].as.ptr);
            span->begin = kEmptyObj;
            span->length = 2;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto so_create_from_type = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_OBJECT ||
            argv[0].as.obj == PROSCENIA_VM_HANDLE_NULL || !h->vtable->create_object_from_type) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_object_t vm_obj = PROSCENIA_VM_HANDLE_NULL;
        const auto st = h->vtable->create_object_from_type(h, argv[0].as.obj, &vm_obj, out_err);
        if (st != PROSCENIA_SCRIPT_OK) {
            return st;
        }
        NativeAssetObject* nat = self->attach_native(h, vm_obj, 114, {});
        (void)nat;
        if (out_res) {
            out_res->as.obj = vm_obj;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto so_attach_native = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_OBJECT ||
            argv[0].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        (void)self->attach_native(h, argv[0].as.obj, 114, {});
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_clip_create = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_OBJECT ||
            argv[0].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        (void)self->attach_native(h, argv[0].as.obj, 74, {});
        return PROSCENIA_SCRIPT_OK;
    };

    auto debug_internal_log = [](void*, proscenia_script_host_t*, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        // Unity 6000.x: Internal_Log_Injected(LogType level, LogOption logOptions,
        //   ref ManagedSpanWrapper msg, IntPtr obj)
        const int32_t log_type =
            (argc >= 1 && (argv[0].kind == PROSCENIA_VAL_I32 || argv[0].kind == PROSCENIA_VAL_OBJECT))
                ? static_cast<int32_t>(argv[0].as.u64 & 0xFFFFFFFFu)
                : 3;
        std::string text;
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_UTF8_VIEW && argv[2].as.utf8.data) {
            text.assign(argv[2].as.utf8.data, argv[2].as.utf8.length);
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            const auto* span = static_cast<const ManagedSpanWrapper*>(argv[2].as.ptr);
            if (span->begin && span->length > 0) {
                const auto* u16 = static_cast<const char16_t*>(span->begin);
                text.reserve(static_cast<size_t>(span->length));
                for (int32_t i = 0; i < span->length; ++i) {
                    const uint16_t c = static_cast<uint16_t>(u16[i]);
                    if (c < 0x80u) text.push_back(static_cast<char>(c));
                    else if (c < 0x800u) {
                        text.push_back(static_cast<char>(0xC0u | (c >> 6u)));
                        text.push_back(static_cast<char>(0x80u | (c & 0x3Fu)));
                    } else {
                        text.push_back(static_cast<char>(0xE0u | (c >> 12u)));
                        text.push_back(static_cast<char>(0x80u | ((c >> 6u) & 0x3Fu)));
                        text.push_back(static_cast<char>(0x80u | (c & 0x3Fu)));
                    }
                }
            }
        }
        // Fallback: if Unity passes (LogType, LogOption, msg, obj), note empty string cleanly.
        const LogLevel lvl = (log_type == 0 || log_type == 1 || log_type == 4) ? LogLevel::Error
                             : (log_type == 2)                                 ? LogLevel::Warning
                                                                               : LogLevel::Info;
        log_message(lvl, "[Unity] " + text);
        return PROSCENIA_SCRIPT_OK;
    };
    auto debug_internal_log_exception = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                           const proscenia_value_t* argv, proscenia_value_t*,
                                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        std::string msg = "<exception>";
        if (h && argc >= 1 && argv[0].kind == PROSCENIA_VAL_OBJECT &&
            argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_object_class &&
            h->vtable->find_method && h->vtable->invoke_method) {
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_method_t m_ts = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->get_object_class(h, argv[0].as.obj, &cls) == PROSCENIA_SCRIPT_OK && cls &&
                h->vtable->find_method(h, cls, "ToString", 0u, &m_ts) == PROSCENIA_SCRIPT_OK && m_ts) {
                proscenia_value_t sv{};
                if (h->vtable->invoke_method(h, m_ts, argv[0].as.obj, 0u, nullptr, &sv, nullptr) ==
                        PROSCENIA_SCRIPT_OK &&
                    sv.kind == PROSCENIA_VAL_UTF8_VIEW && sv.as.utf8.data) {
                    msg.assign(sv.as.utf8.data, sv.as.utf8.length);
                }
            }
        }
        log_message(LogLevel::Error, "[UnityException] " + msg);
        return PROSCENIA_SCRIPT_OK;
    };

    auto graphics_current_rp = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                  const proscenia_value_t*, proscenia_value_t* out_res,
                                  proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !self->assets_ || !h || !h->vtable || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (self->cached_rp_gc_handle_ != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, self->cached_rp_gc_handle_, &resolved) ==
                    PROSCENIA_SCRIPT_OK &&
                resolved != PROSCENIA_VM_HANDLE_NULL) {
                if (out_res) out_res->as.obj = resolved;
                return PROSCENIA_SCRIPT_OK;
            }
        }
        if (self->rp_lookup_attempted_) {
            return PROSCENIA_SCRIPT_OK;
        }
        self->rp_lookup_attempted_ = true;
        // Dynamically locate the active RenderPipelineAsset ScriptableObject (e.g. URP) in
        // globalgamemanagers.assets by matching MonoScript class name — no hardcoded path IDs.
        auto ggm_r = self->assets_->load_file("globalgamemanagers.assets");
        if (!ggm_r) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* ggm = ggm_r.value();
        for (const auto& obj : ggm->file.objects) {
            if (obj.class_id != 114) continue;
            auto pl_r = ggm->file.object_payload(ggm->raw_bytes, obj);
            if (!pl_r) continue;
            auto mb_r = decode_mono_behaviour_header(pl_r.value(), ggm->file.header.big_endian);
            if (!mb_r || mb_r.value().script.path_id == 0) continue;
            auto ms_ref = self->assets_->resolve_pptr(*ggm, mb_r.value().script);
            if (!ms_ref || ms_ref.value().object->class_id != 115) continue;
            auto ms_pl = ms_ref.value().file->file.object_payload(ms_ref.value().file->raw_bytes,
                                                                 *ms_ref.value().object);
            if (!ms_pl) continue;
            auto ms_r = decode_mono_script(ms_pl.value(), ms_ref.value().file->file.header.big_endian);
            if (!ms_r) continue;
            if (ms_r.value().class_name == "UniversalRenderPipelineAsset" ||
                ms_r.value().class_name == "HDRenderPipelineAsset") {
                ResolvedAssetRef rp_ref{ggm, &obj, pl_r.value()};
                auto mat_r = self->materialize_object(h, rp_ref, out_err, 0);
                if (mat_r && mat_r.value() && mat_r.value()->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                    self->cached_rp_gc_handle_ = mat_r.value()->gc_handle;
                    proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->resolve_handle(h, self->cached_rp_gc_handle_, &resolved) ==
                            PROSCENIA_SCRIPT_OK &&
                        out_res) {
                        out_res->as.obj = resolved;
                    }
                    log_message(LogLevel::Info,
                                "GraphicsSettings resolved RenderPipelineAsset: " +
                                    ms_r.value().class_name + " (" + mb_r.value().name + ")");
                }
                break;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto graphics_global_settings = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                       const proscenia_value_t*, proscenia_value_t* out_res,
                                       proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !self->assets_ || !h || !h->vtable || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (self->cached_rp_global_gc_handle_ != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, self->cached_rp_global_gc_handle_, &resolved) ==
                    PROSCENIA_SCRIPT_OK &&
                resolved != PROSCENIA_VM_HANDLE_NULL) {
                if (out_res) out_res->as.obj = resolved;
                return PROSCENIA_SCRIPT_OK;
            }
        }
        if (self->rp_global_lookup_attempted_) {
            return PROSCENIA_SCRIPT_OK;
        }
        self->rp_global_lookup_attempted_ = true;
        auto ggm_r = self->assets_->load_file("globalgamemanagers.assets");
        if (!ggm_r) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* ggm = ggm_r.value();
        for (const auto& obj : ggm->file.objects) {
            if (obj.class_id != 114) continue;
            auto pl_r = ggm->file.object_payload(ggm->raw_bytes, obj);
            if (!pl_r) continue;
            auto mb_r = decode_mono_behaviour_header(pl_r.value(), ggm->file.header.big_endian);
            if (!mb_r || mb_r.value().script.path_id == 0) continue;
            auto ms_ref = self->assets_->resolve_pptr(*ggm, mb_r.value().script);
            if (!ms_ref || ms_ref.value().object->class_id != 115) continue;
            auto ms_pl = ms_ref.value().file->file.object_payload(ms_ref.value().file->raw_bytes,
                                                                 *ms_ref.value().object);
            if (!ms_pl) continue;
            auto ms_r = decode_mono_script(ms_pl.value(), ms_ref.value().file->file.header.big_endian);
            if (!ms_r) continue;
            if (ms_r.value().class_name == "UniversalRenderPipelineGlobalSettings" ||
                ms_r.value().class_name == "HDRenderPipelineGlobalSettings") {
                ResolvedAssetRef gs_ref{ggm, &obj, pl_r.value()};
                auto mat_r = self->materialize_object(h, gs_ref, out_err, 0);
                if (mat_r && mat_r.value() && mat_r.value()->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                    self->cached_rp_global_gc_handle_ = mat_r.value()->gc_handle;
                    proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->resolve_handle(h, self->cached_rp_global_gc_handle_, &resolved) ==
                            PROSCENIA_SCRIPT_OK &&
                        out_res) {
                        out_res->as.obj = resolved;
                    }
                    log_message(LogLevel::Info,
                                "GraphicsSettings resolved global settings: " +
                                    ms_r.value().class_name + " (" + mb_r.value().name + ")");
                }
                break;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto awaitable_wireup = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                               proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        // Proscenia drives Awaitable.OnUpdate() / OnEndOfFrame() explicitly from the frame loop.
        return PROSCENIA_SCRIPT_OK;
    };

    auto obj_clone_single_parent = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
            h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
        }
        if (auto* nat = self->find_native_mut(cached)) {
            if (!nat->is_prefab_template && (nat->class_id == 1 || nat->owner_go)) {
                NativeAssetObject* p_tr = nullptr;
                if (argc >= 2) {
                    void* pc = (argv[1].kind == PROSCENIA_VAL_PTR) ? argv[1].as.ptr : nullptr;
                    if (!pc && argv[1].kind == PROSCENIA_VAL_OBJECT && argv[1].as.obj &&
                        h->vtable->get_field_ptr) {
                        (void)h->vtable->get_field_ptr(h, argv[1].as.obj, "m_CachedPtr", &pc);
                    }
                    if (auto* pn = self->find_native_mut(pc)) {
                        p_tr = (pn->class_id == 4 || pn->class_id == 224) ? pn : pn->transform;
                    }
                }
                char cbuf[256] = {};
                proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
                nat = self->clone_hierarchy(h, nat, p_tr, &cerr);
            } else {
                mark_hierarchy_prefab(nat, false);
                self->awaken_hierarchy_immediate(h, nat);
            }
            if (nat->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->resolve_handle && out_res) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, nat->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                    out_res->as.obj = obj;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto obj_clone_single_parent_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (auto* nat = self->find_native_mut(argv[0].as.ptr)) {
            NativeAssetObject* p_tr = nullptr;
            if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                if (auto* parent_nat = self->find_native_mut(argv[1].as.ptr)) {
                    p_tr = (parent_nat->class_id == 4 || parent_nat->class_id == 224)
                               ? parent_nat
                               : parent_nat->transform;
                }
            }
            if (!nat->is_prefab_template && (nat->class_id == 1 || nat->owner_go)) {
                char cbuf[256] = {};
                proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
                nat = self->clone_hierarchy(h, nat, p_tr, &cerr);
            } else {
                mark_hierarchy_prefab(nat, false);
                auto* tr = (nat->class_id == 4 || nat->class_id == 224) ? nat : nat->transform;
                if (!tr && nat->owner_go) tr = nat->owner_go->transform;
                if (tr && p_tr && tr != p_tr && !tr->parent) {
                    tr->parent = p_tr;
                    p_tr->children.push_back(tr);
                }
                self->awaken_hierarchy_immediate(h, nat);
            }
            if (nat->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr &&
                out_res) {
                void* gc_ptr = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, nat->gc_handle, &gc_ptr) ==
                    PROSCENIA_SCRIPT_OK) {
                    out_res->as.ptr = gc_ptr;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mb_start_coroutine = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 2 || argv[1].kind != PROSCENIA_VAL_OBJECT ||
            argv[1].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        void* owner_ptr = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!owner_ptr && argv[0].kind == PROSCENIA_VAL_OBJECT &&
            argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &owner_ptr);
        }
        NativeAssetObject* owner = owner_ptr ? self->find_native_mut(owner_ptr) : nullptr;
        proscenia_vm_object_t enum_obj = argv[1].as.obj;

        // Allocate UnityEngine.Coroutine handle first.
        proscenia_vm_object_t co_obj = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object) {
            const auto cls_co =
                self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Coroutine");
            if (cls_co != PROSCENIA_VM_HANDLE_NULL) {
                (void)h->vtable->create_object(h, cls_co, &co_obj, out_err);
            }
        }
        // Pin coroutine and enumerator across MoveNext() so GC cannot sweep them mid-step.
        proscenia_vm_gc_handle_t co_gc = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_gc_handle_t en_gc = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->retain_handle) {
            if (co_obj != PROSCENIA_VM_HANDLE_NULL) {
                (void)h->vtable->retain_handle(h, co_obj, 0, &co_gc);
            }
            (void)h->vtable->retain_handle(h, enum_obj, 0, &en_gc);
        }
        // Step MoveNext() synchronously once (matches standard Unity StartCoroutine semantics).
        bool keep_running = false;
        proscenia_vm_class_t ecls = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->get_object_class && h->vtable->find_method && h->vtable->invoke_method) {
            proscenia_vm_method_t m_next = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->get_object_class(h, enum_obj, &ecls) == PROSCENIA_SCRIPT_OK &&
                h->vtable->find_method(h, ecls, "MoveNext", 0u, &m_next) == PROSCENIA_SCRIPT_OK) {
                char ebuf[256] = {};
                proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
                proscenia_value_t rv{};
                const auto st =
                    h->vtable->invoke_method(h, m_next, enum_obj, 0u, nullptr, &rv, &eb);
                if (st == PROSCENIA_SCRIPT_OK) {
                    keep_running = (rv.as.b != 0);
                } else {
                    log_message(LogLevel::Warning,
                                std::string("StartCoroutine.MoveNext warning: ") + ebuf);
                }
            }
        }
        if (keep_running && en_gc != PROSCENIA_VM_HANDLE_NULL) {
            UnityObjectBridge::ActiveCoroutine entry{};
            entry.owner = owner;
            entry.coroutine_gc = co_gc;
            entry.stack.push_back(en_gc);
            const size_t new_idx = self->coroutines_.size();
            self->coroutines_.push_back(std::move(entry));
            if (ecls != PROSCENIA_VM_HANDLE_NULL) {
                self->inspect_coroutine_yield(h, new_idx, enum_obj, ecls, 0);
            }
        } else if (h->vtable->release_handle) {
            if (co_gc != PROSCENIA_VM_HANDLE_NULL) h->vtable->release_handle(h, co_gc);
            if (en_gc != PROSCENIA_VM_HANDLE_NULL) h->vtable->release_handle(h, en_gc);
        }
        if (out_res) {
            out_res->as.obj = co_obj;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mb_stop_coroutine_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 || argv[1].kind != PROSCENIA_VAL_OBJECT ||
            argv[1].as.obj == PROSCENIA_VM_HANDLE_NULL || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        for (auto& co : self->coroutines_) {
            if (co.cancelled) continue;
            proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
            if (co.coroutine_gc != PROSCENIA_VM_HANDLE_NULL &&
                h->vtable->resolve_handle(h, co.coroutine_gc, &resolved) == PROSCENIA_SCRIPT_OK &&
                resolved == argv[1].as.obj) {
                co.cancelled = true;
            } else if (!co.stack.empty() && co.stack.front() != PROSCENIA_VM_HANDLE_NULL &&
                       h->vtable->resolve_handle(h, co.stack.front(), &resolved) ==
                           PROSCENIA_SCRIPT_OK &&
                       resolved == argv[1].as.obj) {
                co.cancelled = true;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mb_stop_all_coroutines = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 1) return PROSCENIA_SCRIPT_OK;
        void* owner_ptr = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!owner_ptr && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj && h &&
            h->vtable && h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &owner_ptr);
        }
        if (!owner_ptr) return PROSCENIA_SCRIPT_OK;
        const auto* owner = self->find_native(owner_ptr);
        for (auto& co : self->coroutines_) {
            if (co.owner == owner) co.cancelled = true;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_get_fs = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                            proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (self && self->fullscreen_mode_ != 3) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_set_fs = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            const bool fs = (argv[0].kind == PROSCENIA_VAL_BOOL) ? (argv[0].as.b != 0)
                                                              : (argv[0].as.i32 != 0);
            self->fullscreen_mode_ = fs ? 1 : 3;
            if (self->screen_mode_cb_) {
                self->screen_mode_cb_(self->screen_width_, self->screen_height_,
                                      self->fullscreen_mode_);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_fs_mode = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                             proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = self ? self->fullscreen_mode_ : 3; // FullScreenMode.Windowed
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_set_fs_mode = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            int32_t mode = 3;
            if (argv[0].kind == PROSCENIA_VAL_I32) {
                mode = argv[0].as.i32;
            } else if (argv[0].kind == PROSCENIA_VAL_U32) {
                mode = static_cast<int32_t>(argv[0].as.u32);
            }
            self->fullscreen_mode_ = std::clamp(mode, 0, 3);
            if (self->screen_mode_cb_) {
                self->screen_mode_cb_(self->screen_width_, self->screen_height_,
                                      self->fullscreen_mode_);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_set_res = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2) return PROSCENIA_SCRIPT_OK;
        const int32_t w = (argv[0].kind == PROSCENIA_VAL_I32) ? argv[0].as.i32 : self->screen_width_;
        const int32_t h = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : self->screen_height_;
        int32_t mode = self->fullscreen_mode_;
        if (argc >= 3) {
            if (argv[2].kind == PROSCENIA_VAL_BOOL) {
                mode = (argv[2].as.b != 0) ? 1 : 3;
            } else if (argv[2].kind == PROSCENIA_VAL_I32) {
                mode = std::clamp(argv[2].as.i32, 0, 3);
            } else if (argv[2].kind == PROSCENIA_VAL_U32) {
                mode = std::clamp(static_cast<int32_t>(argv[2].as.u32), 0, 3);
            }
        }
        if (w > 0 && h > 0) {
            self->screen_width_ = w;
            self->screen_height_ = h;
        }
        self->fullscreen_mode_ = mode;
        if (self->screen_mode_cb_) {
            self->screen_mode_cb_(self->screen_width_, self->screen_height_,
                                  self->fullscreen_mode_);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_cur_res = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            struct UnityRes {
                int32_t w;
                int32_t h;
                uint32_t num;
                uint32_t den;
            };
            const UnityRes res{self ? self->screen_width_ : 1280,
                               self ? self->screen_height_ : 720, 60u, 1u};
            std::memcpy(argv[0].as.ptr, &res, sizeof(res));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_set_sort_order = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->sorting_order = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_get_sort_order = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = n ? n->sorting_order : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_set_sort_layer = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->sorting_layer_id = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_get_sort_layer = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = n ? n->sorting_layer_id : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_set_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->renderer_enabled = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_get_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (!n || n->renderer_enabled) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_set_sprite = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->sr_sprite = self->find_native_mut(extract_native_ptr(h, argv[1]));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_get_sprite_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1 && h->vtable->resolve_handle && out_res) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            if (n && n->sr_sprite && n->sr_sprite->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, n->sr_sprite->gc_handle, &obj) ==
                    PROSCENIA_SCRIPT_OK) {
                    out_res->as.obj = obj;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_get_sprite = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) { out_res->kind = PROSCENIA_VAL_PTR; out_res->as.ptr = nullptr; }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1 && h->vtable->get_gc_handle_intptr && out_res) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            if (n && n->sr_sprite && n->sr_sprite->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                void* p = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, n->sr_sprite->gc_handle, &p) ==
                    PROSCENIA_SCRIPT_OK) {
                    out_res->as.ptr = p;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_set_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                std::memcpy(&n->sr_color, argv[1].as.ptr, sizeof(Color));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_get_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            const Color col = n ? n->sr_color : Color{1.0f, 1.0f, 1.0f, 1.0f};
            std::memcpy(argv[1].as.ptr, &col, sizeof(Color));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_set_flip_x = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->sr_flip_x = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_get_flip_x = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (n && n->sr_flip_x) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_set_flip_y = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->sr_flip_y = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_get_flip_y = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (n && n->sr_flip_y) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_os_family = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
#if defined(__APPLE__)
            out_res->as.i32 = 1; // OperatingSystemFamily.MacOSX
#elif defined(_WIN32)
            out_res->as.i32 = 2; // OperatingSystemFamily.Windows
#elif defined(__linux__)
            out_res->as.i32 = 3; // OperatingSystemFamily.Linux
#else
            out_res->as.i32 = 0; // OperatingSystemFamily.Other
#endif
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto obj_clone_single = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (auto* nat = self->find_native_mut(argv[0].as.ptr)) {
            if (!nat->is_prefab_template && (nat->class_id == 1 || nat->owner_go)) {
                char cbuf[256] = {};
                proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
                nat = self->clone_hierarchy(h, nat, nullptr, &cerr);
            } else {
                mark_hierarchy_prefab(nat, false);
                self->awaken_hierarchy_immediate(h, nat);
            }
            // Unity 6's Internal_CloneSingle_Injected returns IntPtr decoded by
            // UnmarshalUnityObject via GCHandle.FromIntPtr -> Target.
            if (nat->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr) {
                void* gc_ptr = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, nat->gc_handle, &gc_ptr) ==
                        PROSCENIA_SCRIPT_OK &&
                    out_res) {
                    out_res->as.ptr = gc_ptr;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto app_get_platform = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                               proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
#if defined(__APPLE__)
#if TARGET_OS_IPHONE
            out_res->as.i32 = 8; // RuntimePlatform.IPhonePlayer
#else
            out_res->as.i32 = 1; // RuntimePlatform.OSXPlayer
#endif
#elif defined(_WIN32)
            out_res->as.i32 = 2; // RuntimePlatform.WindowsPlayer
#elif defined(__ANDROID__)
            out_res->as.i32 = 11; // RuntimePlatform.Android
#else
            out_res->as.i32 = 13; // RuntimePlatform.LinuxPlayer
#endif
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto app_get_is_playing = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                 proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto app_get_data_path_str = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                    const proscenia_value_t*, proscenia_value_t* out_res,
                                    proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        return return_managed_u16_str(h, self ? self->data_path_utf16_ : std::u16string{}, out_res,
                                      out_err);
    };
    auto app_get_streaming_path_str = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                         const proscenia_value_t*, proscenia_value_t* out_res,
                                         proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        return return_managed_u16_str(
            h, self ? self->streaming_assets_path_utf16_ : std::u16string{}, out_res, out_err);
    };
    auto app_get_persistent_path_str = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                          const proscenia_value_t*, proscenia_value_t* out_res,
                                          proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        return return_managed_u16_str(
            h, self ? self->persistent_data_path_utf16_ : std::u16string{}, out_res, out_err);
    };
    auto app_get_temp_path_str = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                    const proscenia_value_t*, proscenia_value_t* out_res,
                                    proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        return return_managed_u16_str(h, self ? self->temp_cache_path_utf16_ : std::u16string{},
                                      out_res, out_err);
    };
    auto app_get_data_path = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = self->data_path_utf16_.data();
            span->length = static_cast<int32_t>(self->data_path_utf16_.size());
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_get_streaming_path = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = self->streaming_assets_path_utf16_.data();
            span->length = static_cast<int32_t>(self->streaming_assets_path_utf16_.size());
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_get_persistent_path = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = self->persistent_data_path_utf16_.data();
            span->length = static_cast<int32_t>(self->persistent_data_path_utf16_.size());
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_get_temp_path = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = self->temp_cache_path_utf16_.data();
            span->length = static_cast<int32_t>(self->temp_cache_path_utf16_.size());
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto app_get_system_language = [](void*, proscenia_script_host_t*, uint32_t,
                                      const proscenia_value_t*, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 10; // SystemLanguage.English
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto app_get_is_editor = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto go_internal_create = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_OBJECT ||
            argv[0].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        std::string name;
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_UTF8_VIEW && argv[1].as.utf8.data) {
            name.assign(argv[1].as.utf8.data, argv[1].as.utf8.length);
        }
        NativeAssetObject* go_nat = self->attach_native(h, argv[0].as.obj, 1, name);
        if (self->cls_transform_ != PROSCENIA_VM_HANDLE_NULL && h->vtable->create_object) {
            proscenia_vm_object_t tr_obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object(h, self->cls_transform_, &tr_obj, out_err) ==
                    PROSCENIA_SCRIPT_OK &&
                tr_obj != PROSCENIA_VM_HANDLE_NULL) {
                NativeAssetObject* tr_nat = self->attach_native(h, tr_obj, 4, name);
                tr_nat->owner_go = go_nat;
                go_nat->transform = tr_nat;
                go_nat->components.push_back(tr_nat);
            }
        }
        log_message(LogLevel::Info, "GameObject.Internal_CreateGameObject ok: " + name);
        return PROSCENIA_SCRIPT_OK;
    };

    auto go_add_component = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const bool return_object = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_OBJECT);
        if (out_res) {
            out_res->kind = return_object ? PROSCENIA_VAL_OBJECT : PROSCENIA_VAL_PTR;
            if (return_object) {
                out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            } else {
                out_res->as.ptr = nullptr;
            }
        }
        if (!self || !h || argc < 2 || argv[1].kind != PROSCENIA_VAL_OBJECT ||
            argv[1].as.obj == PROSCENIA_VM_HANDLE_NULL || !h->vtable->create_object_from_type) {
            return PROSCENIA_SCRIPT_OK;
        }
        NativeAssetObject* go_nat = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!go_nat) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_object_t comp_obj = PROSCENIA_VM_HANDLE_NULL;
        const auto st = h->vtable->create_object_from_type(h, argv[1].as.obj, &comp_obj, out_err);
        if (st != PROSCENIA_SCRIPT_OK || comp_obj == PROSCENIA_VM_HANDLE_NULL) {
            return st;
        }
        NativeAssetObject* comp_nat = self->attach_native(h, comp_obj, 114, go_nat->name_utf8);
        if (h->vtable->get_object_class) {
            proscenia_vm_class_t actual_cls = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->get_object_class(h, comp_obj, &actual_cls) == PROSCENIA_SCRIPT_OK) {
                auto has_m = [&](const char* nm, uint32_t np) -> bool {
                    if (!h->vtable->find_method) return false;
                    proscenia_vm_method_t pm = PROSCENIA_VM_HANDLE_NULL;
                    return h->vtable->find_method(h, actual_cls, nm, np, &pm) == PROSCENIA_SCRIPT_OK &&
                           pm != PROSCENIA_VM_HANDLE_NULL;
                };
                if (actual_cls == self->cls_canvas_ ||
                    (self->cls_canvas_ == PROSCENIA_VM_HANDLE_NULL &&
                     has_m("get_overrideSorting", 0u))) {
                    comp_nat->class_id = 223;
                    self->cls_canvas_ = actual_cls;
                } else if (actual_cls == self->cls_canvas_group_ ||
                           (self->cls_canvas_group_ == PROSCENIA_VM_HANDLE_NULL &&
                            has_m("get_ignoreParentGroups", 0u))) {
                    comp_nat->class_id = 225;
                    self->cls_canvas_group_ = actual_cls;
                } else if (actual_cls == self->cls_canvas_renderer_ ||
                           (self->cls_canvas_renderer_ == PROSCENIA_VM_HANDLE_NULL &&
                            has_m("get_hasPopInstruction", 0u))) {
                    comp_nat->class_id = 222;
                    self->cls_canvas_renderer_ = actual_cls;
                } else if (actual_cls == self->cls_rect_transform_ ||
                           (has_m("get_sizeDelta", 0u) && has_m("get_anchorMin", 0u))) {
                    comp_nat->class_id = 224;
                } else if (actual_cls == self->cls_transform_) {
                    comp_nat->class_id = 4;
                } else if (actual_cls == self->cls_sprite_renderer_ ||
                           (has_m("get_flipX", 0u) && has_m("get_sprite", 0u))) {
                    comp_nat->class_id = 212;
                } else if (actual_cls == self->cls_mesh_filter_ ||
                           has_m("get_sharedMesh", 0u)) {
                    comp_nat->class_id = 33;
                } else if (actual_cls == self->cls_mesh_renderer_ ||
                           has_m("get_subMeshStartIndex", 0u)) {
                    comp_nat->class_id = 23;
                } else if (actual_cls == self->cls_camera_ || has_m("get_orthographicSize", 0u)) {
                    comp_nat->class_id = 20;
                }
                if (has_m("get_onClick", 0u)) {
                    comp_nat->is_button = true;
                }
                if (has_m("get_uvRect", 0u) && has_m("set_texture", 1u)) {
                    comp_nat->ui_has_graphic = true;
                    comp_nat->ui_is_raw_image = true;
                } else if (has_m("get_sprite", 0u) && has_m("get_type", 0u)) {
                    comp_nat->ui_has_graphic = true;
                    comp_nat->ui_is_raw_image = false;
                } else if (has_m("get_text", 0u) && has_m("set_text", 1u)) {
                    comp_nat->ui_has_text = true;
                    comp_nat->ui_is_tmp = has_m("get_fontSizeMax", 0u);
                }
                if (has_m("get_showMaskGraphic", 0u)) {
                    comp_nat->ui_has_mask = true;
                }
                if (has_m("get_isOn", 0u)) {
                    comp_nat->is_toggle = true;
                }
                if (has_m("get_normalizedValue", 0u) && has_m("set_normalizedValue", 1u)) {
                    comp_nat->is_slider = true;
                }
                if (!comp_nat->is_button && !comp_nat->is_toggle && !comp_nat->is_dropdown &&
                    !comp_nat->is_slider &&
                    (has_m("OnPointerDown", 1u) || has_m("OnPointerUp", 1u) ||
                     has_m("OnPointerClick", 1u))) {
                    comp_nat->is_pointer_handler = true;
                }
                // Check Canvas after lazy-resolving UIModule class handles as well.
                if (comp_nat->class_id == 114 && has_m("get_overrideSorting", 0u)) {
                    comp_nat->class_id = 223;
                    self->cls_canvas_ = actual_cls;
                } else if (comp_nat->class_id == 114 && has_m("get_ignoreParentGroups", 0u)) {
                    comp_nat->class_id = 225;
                    self->cls_canvas_group_ = actual_cls;
                } else if (comp_nat->class_id == 114 && has_m("get_hasPopInstruction", 0u)) {
                    comp_nat->class_id = 222;
                    self->cls_canvas_renderer_ = actual_cls;
                }
            }
        }
        if (comp_nat->class_id == 224 && go_nat->transform && go_nat->transform != comp_nat) {
            // Unity replaces a GameObject's Transform with RectTransform when added at runtime
            // (e.g. TMP_Dropdown creating Blocker via new GameObject("Blocker")).
            NativeAssetObject* old_tr = go_nat->transform;
            comp_nat->parent = old_tr->parent;
            if (old_tr->parent) {
                for (auto*& ch : old_tr->parent->children) {
                    if (ch == old_tr) ch = comp_nat;
                }
            }
            comp_nat->children = old_tr->children;
            for (auto* ch : comp_nat->children) {
                if (ch) ch->parent = comp_nat;
            }
            go_nat->transform = comp_nat;
        }
        comp_nat->owner_go = go_nat;
        go_nat->components.push_back(comp_nat);
        // Unity UGUI Graphic subclasses carry [RequireComponent(typeof(CanvasRenderer))].
        // Native AddComponent creates CanvasRenderer implicitly when missing so Graphic.canvasRenderer
        // (and Toggle/CrossFadeAlpha/SetColor) works on dynamically constructed UI hierarchies.
        if ((comp_nat->ui_has_graphic || comp_nat->ui_has_text) &&
            self->cls_canvas_renderer_ != PROSCENIA_VM_HANDLE_NULL && h->vtable->create_object) {
            bool has_cr = false;
            for (const auto* existing : go_nat->components) {
                if (existing && existing->class_id == 222) {
                    has_cr = true;
                    break;
                }
            }
            if (!has_cr) {
                proscenia_vm_object_t cr_obj = PROSCENIA_VM_HANDLE_NULL;
                char cr_err_buf[128] = {};
                proscenia_error_buf_t cr_err{cr_err_buf, sizeof(cr_err_buf)};
                if (h->vtable->create_object(h, self->cls_canvas_renderer_, &cr_obj, &cr_err) ==
                        PROSCENIA_SCRIPT_OK &&
                    cr_obj != PROSCENIA_VM_HANDLE_NULL) {
                    NativeAssetObject* cr_nat =
                        self->attach_native(h, cr_obj, 222, go_nat->name_utf8);
                    cr_nat->owner_go = go_nat;
                    go_nat->components.push_back(cr_nat);
                }
            }
        }
        if (comp_nat->gc_handle != PROSCENIA_VM_HANDLE_NULL && out_res) {
            if (return_object && h->vtable->resolve_handle) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, comp_nat->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                    out_res->as.obj = obj;
                }
            } else if (!return_object && h->vtable->get_gc_handle_intptr) {
                void* gc_ptr = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, comp_nat->gc_handle, &gc_ptr) ==
                    PROSCENIA_SCRIPT_OK) {
                    out_res->as.ptr = gc_ptr;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto obj_destroy = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
            h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
        }
        if (auto* nat = self->find_native_mut(cached)) {
            if (nat->class_id == 1 && !nat->is_prefab_template) {
                nat->active_self = false;
                if (nat->transform && nat->transform->parent) {
                    auto& siblings = nat->transform->parent->children;
                    siblings.erase(std::remove(siblings.begin(), siblings.end(), nat->transform),
                                   siblings.end());
                    nat->transform->parent = nullptr;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto obj_dont_destroy_on_load = [](void*, proscenia_script_host_t*, uint32_t,
                                       const proscenia_value_t*, proscenia_value_t*,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        return PROSCENIA_SCRIPT_OK;
    };

    auto quality_active_color_space = [](void*, proscenia_script_host_t*, uint32_t,
                                         const proscenia_value_t*, proscenia_value_t* out_res,
                                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0; // ColorSpace.Gamma (public UnityEngine.ColorSpace enum)
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto font_engine_unsupported = [](void*, proscenia_script_host_t*, uint32_t,
                                      const proscenia_value_t*, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 2; // FontEngineError.Invalid_File_Format (no native FreeType yet)
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto gfx_rt_format = [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
                            proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        // Public UnityEngine.Experimental.Rendering.GraphicsFormat values (minimal subset):
        //   None=0, R8G8B8A8_SRGB=4, R8G8B8A8_UNorm=8, R16G16B16A16_SFloat=48.
        const int32_t rt_fmt =
            (argc >= 1 && (argv[0].kind == PROSCENIA_VAL_I32 || argv[0].kind == PROSCENIA_VAL_U32))
                ? argv[0].as.i32
                : 0;
        const bool is_srgb = (argc >= 2 && argv[1].kind == PROSCENIA_VAL_BOOL && argv[1].as.b != 0);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            if (rt_fmt == 1) out_res->as.i32 = 0;               // Depth -> None
            else if (rt_fmt == 2) out_res->as.i32 = 48;         // ARGBHalf -> R16G16B16A16_SFloat
            else out_res->as.i32 = is_srgb ? 4 : 8;             // ARGB32/Default -> RGBA8
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto sysinfo_compatible_fmt = [](void*, proscenia_script_host_t*, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 =
                (argc >= 1 && (argv[0].kind == PROSCENIA_VAL_I32 || argv[0].kind == PROSCENIA_VAL_U32))
                    ? argv[0].as.i32
                    : 8; // R8G8B8A8_UNorm
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto gfx_depth_from_bits = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        const int32_t bits =
            (argc >= 1 && (argv[0].kind == PROSCENIA_VAL_I32 || argv[0].kind == PROSCENIA_VAL_U32))
                ? argv[0].as.i32
                : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            if (bits <= 0) out_res->as.i32 = 0;         // GraphicsFormat.None
            else if (bits <= 16) out_res->as.i32 = 90;  // D16_UNorm
            else if (bits <= 24) out_res->as.i32 = 93;  // D24_UNorm_S8_UInt
            else out_res->as.i32 = 94;                  // D32_SFloat_S8_UInt
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto sysinfo_gfx_device_type = [](void*, proscenia_script_host_t*, uint32_t,
                                      const proscenia_value_t*, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
#if defined(__APPLE__)
            out_res->as.i32 = 16; // GraphicsDeviceType.Metal
#else
            out_res->as.i32 = 4; // GraphicsDeviceType.Null
#endif
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto sysinfo_vendor = [](void*, proscenia_script_host_t*, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        static const char16_t kV[] = u"Apple";
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = kV;
            span->length = 5;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_gpu_name_str = [](void*, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
                                   proscenia_value_t* out_res,
                                   proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (!out_res) return PROSCENIA_SCRIPT_OK;
        out_res->kind = PROSCENIA_VAL_OBJECT;
        out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        if (h && h->vtable && h->vtable->create_string) {
            constexpr const char* kGpu = "Apple Metal";
            proscenia_vm_object_t s = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_string(h, {kGpu, std::strlen(kGpu)}, &s, out_err) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = s;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_gpu_name = [](void*, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        static const char16_t kN[] = u"Proscenia Metal";
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = kN;
            span->length = 12;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_gpu_ver = [](void*, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        static const char16_t kVer[] = u"Metal";
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = kVer;
            span->length = 5;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_max_instances = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 1023;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto sysinfo_shader_level = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                   proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 50;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto sysinfo_max_tex_size = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                   proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 16384;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto sysinfo_format_supported = [](void*, proscenia_script_host_t*, uint32_t,
                                       const proscenia_value_t*, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rt_internal_create = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1 && argv[0].kind == PROSCENIA_VAL_OBJECT &&
            argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL) {
            (void)self->attach_native(h, argv[0].as.obj, 84, "RenderTexture");
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_temporary_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->create_object || !out_res) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto cls_rt =
            self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "RenderTexture");
        if (cls_rt == PROSCENIA_VM_HANDLE_NULL) return PROSCENIA_SCRIPT_OK;
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object(h, cls_rt, &obj, out_err) != PROSCENIA_SCRIPT_OK ||
            obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        NativeAssetObject* nat = self->attach_native(h, obj, 84, "TemporaryRenderTexture");
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            int32_t wh[2]{};
            std::memcpy(wh, argv[0].as.ptr, sizeof(wh));
            if (wh[0] > 0) nat->rt_width = wh[0];
            if (wh[1] > 0) nat->rt_height = wh[1];
        }
        out_res->as.obj = obj;
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_temporary_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->create_object || !h->vtable->get_gc_handle_intptr ||
            !out_res) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto cls_rt =
            self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "RenderTexture");
        if (cls_rt == PROSCENIA_VM_HANDLE_NULL) return PROSCENIA_SCRIPT_OK;
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object(h, cls_rt, &obj, out_err) != PROSCENIA_SCRIPT_OK ||
            obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        NativeAssetObject* nat = self->attach_native(h, obj, 84, "TemporaryRenderTexture");
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            int32_t wh[2]{};
            std::memcpy(wh, argv[0].as.ptr, sizeof(wh));
            if (wh[0] > 0) nat->rt_width = wh[0];
            if (wh[1] > 0) nat->rt_height = wh[1];
        }
        void* gc_ptr = nullptr;
        if (h->vtable->get_gc_handle_intptr(h, nat->gc_handle, &gc_ptr) == PROSCENIA_SCRIPT_OK) {
            out_res->as.ptr = gc_ptr;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rt_set_width = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                nat->rt_width = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_width = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            void* p = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!p && argc >= 1 && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj && h &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &p);
            }
            const auto* nat = (self && p) ? self->find_native(p) : nullptr;
            out_res->as.i32 = nat ? nat->rt_width : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_height = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                nat->rt_height = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_height = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            void* p = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!p && argc >= 1 && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj && h &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &p);
            }
            const auto* nat = (self && p) ? self->find_native(p) : nullptr;
            out_res->as.i32 = nat ? nat->rt_height : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_gfx_fmt = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                nat->rt_graphics_format = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_gfx_fmt = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* nat =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = nat ? nat->rt_graphics_format : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_depth_fmt = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                nat->rt_depth_format = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_depth_fmt = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* nat =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = nat ? nat->rt_depth_format : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_mip_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                nat->rt_mip_count = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_noop = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                      proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_true = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                      proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto gfx_is_depth_stencil = [](void*, proscenia_script_host_t*, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        const int32_t fmt = (argc >= 1) ? argv[0].as.i32 : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (fmt >= 90 && fmt <= 95) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto gfx_is_srgb = [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
                          proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        const int32_t fmt =
            (argc >= 1 && (argv[0].kind == PROSCENIA_VAL_I32 || argv[0].kind == PROSCENIA_VAL_U32))
                ? argv[0].as.i32
                : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (fmt == 4) ? 1 : 0; // R8G8B8A8_SRGB
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto bindings_free = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        // OutStringMarshaller calls Free() on ManagedSpanWrapper buffers; Proscenia owns those
        // UTF-16 buffers inside NativeAssetObject / UnityObjectBridge.
        return PROSCENIA_SCRIPT_OK;
    };

    auto go_get_transform_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR) return PROSCENIA_SCRIPT_OK;
        const auto* nat = self->find_native(argv[0].as.ptr);
        const auto* tr = !nat ? nullptr
                              : nat->transform ? nat->transform
                              : (nat->class_id == 4 || nat->class_id == 224) ? nat
                              : (nat->owner_go ? nat->owner_go->transform : nullptr);
        if (tr && tr->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr &&
            out_res) {
            void* p = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, tr->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = p;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto go_get_transform = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
            h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
        }
        const auto* nat = self->find_native(cached);
        const auto* owner = nat ? (nat->class_id == 1 ? nat : nat->owner_go) : nullptr;
        const auto* tr = owner ? owner->transform : nullptr;
        if (tr && tr->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->resolve_handle && out_res) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, tr->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto comp_get_game_object = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_OBJECT ||
            !h->vtable->get_field_ptr || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        void* cached = nullptr;
        (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
        const auto* nat = self->find_native(cached);
        const auto* go = nat ? (nat->class_id == 1 ? nat : nat->owner_go) : nullptr;
        if (go && go->gc_handle != PROSCENIA_VM_HANDLE_NULL && out_res) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, go->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto comp_get_game_object_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR) return PROSCENIA_SCRIPT_OK;
        const auto* nat = self->find_native(argv[0].as.ptr);
        const auto* go = nat ? (nat->class_id == 1 ? nat : nat->owner_go) : nullptr;
        if (go && go->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr &&
            out_res) {
            void* p = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, go->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = p;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto go_find = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_UTF8_VIEW ||
            !argv[0].as.utf8.data || argv[0].as.utf8.length == 0) {
            return PROSCENIA_SCRIPT_OK;
        }
        std::string_view path(argv[0].as.utf8.data, argv[0].as.utf8.length);
        const bool from_root = (path.front() == '/');
        if (from_root) {
            path.remove_prefix(1);
            if (path.empty()) return PROSCENIA_SCRIPT_OK;
        }
        const size_t slash = path.find('/');
        const std::string_view first =
            (slash == std::string_view::npos) ? path : path.substr(0, slash);
        const std::string_view rest =
            (slash == std::string_view::npos) ? std::string_view{} : path.substr(slash + 1);
        const std::u16string rest_u16 = rest.empty() ? std::u16string{} : utf8_to_utf16_basic(rest);
        const NativeAssetObject* found = nullptr;
        for (const auto& up : self->objects_) {
            const auto* go = up.get();
            if (!go || go->class_id != 1 || go->is_prefab_template) continue;
            if (!is_go_hierarchy_active(go)) continue;
            if (from_root && go->transform && go->transform->parent != nullptr) continue;
            if (go->name_utf8 != first) continue;
            if (rest.empty()) {
                found = go;
                break;
            }
            if (go->transform) {
                if (const auto* tr =
                        UnityObjectBridge::find_relative_transform(go->transform, rest_u16, true)) {
                    if (tr->owner_go && is_go_hierarchy_active(tr->owner_go)) {
                        found = tr->owner_go;
                        break;
                    }
                }
            }
        }
        if (found && found->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->resolve_handle &&
            out_res) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, found->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_find_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_UTF8_VIEW ||
            !argv[0].as.utf8.data || argv[0].as.utf8.length == 0) {
            return PROSCENIA_SCRIPT_OK;
        }
        std::string_view path(argv[0].as.utf8.data, argv[0].as.utf8.length);
        const bool from_root = (path.front() == '/');
        if (from_root) {
            path.remove_prefix(1);
            if (path.empty()) return PROSCENIA_SCRIPT_OK;
        }
        const size_t slash = path.find('/');
        const std::string_view first =
            (slash == std::string_view::npos) ? path : path.substr(0, slash);
        const std::string_view rest =
            (slash == std::string_view::npos) ? std::string_view{} : path.substr(slash + 1);
        const std::u16string rest_u16 = rest.empty() ? std::u16string{} : utf8_to_utf16_basic(rest);
        const NativeAssetObject* found = nullptr;
        for (const auto& up : self->objects_) {
            const auto* go = up.get();
            if (!go || go->class_id != 1 || go->is_prefab_template) continue;
            if (!is_go_hierarchy_active(go)) continue;
            if (from_root && go->transform && go->transform->parent != nullptr) continue;
            if (go->name_utf8 != first) continue;
            if (rest.empty()) {
                found = go;
                break;
            }
            if (go->transform) {
                if (const auto* tr =
                        UnityObjectBridge::find_relative_transform(go->transform, rest_u16, true)) {
                    if (tr->owner_go && is_go_hierarchy_active(tr->owner_go)) {
                        found = tr->owner_go;
                        break;
                    }
                }
            }
        }
        if (found && found->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
            h->vtable->get_gc_handle_intptr && out_res) {
            void* p = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, found->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = p;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_send_message = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 || argv[1].kind != PROSCENIA_VAL_UTF8_VIEW ||
            !argv[1].as.utf8.data || argv[1].as.utf8.length == 0 ||
            !h->vtable->resolve_handle || !h->vtable->get_object_class ||
            !h->vtable->find_method || !h->vtable->invoke_method) {
            return PROSCENIA_SCRIPT_OK;
        }
        void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
            h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
        }
        const NativeAssetObject* go = self->find_native(cached);
        if (!go || go->class_id != 1) return PROSCENIA_SCRIPT_OK;
        const std::string mname(argv[1].as.utf8.data, argv[1].as.utf8.length);
        const bool has_val =
            (argc >= 3 && argv[2].kind == PROSCENIA_VAL_OBJECT && argv[2].as.obj != PROSCENIA_VM_HANDLE_NULL);
        const size_t n_comp = go->components.size();
        for (size_t i = 0; i < n_comp; ++i) {
            const NativeAssetObject* comp = go->components[i];
            if (!comp || comp->class_id != 114 || !comp->enabled ||
                comp->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, comp->gc_handle, &obj) != PROSCENIA_SCRIPT_OK || !obj ||
                h->vtable->get_object_class(h, obj, &cls) != PROSCENIA_SCRIPT_OK || !cls) {
                continue;
            }
            proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
            char ebuf[256] = {};
            proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
            if (has_val && h->vtable->find_method(h, cls, mname.c_str(), 1u, &m) == PROSCENIA_SCRIPT_OK &&
                m != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_value_t av = argv[2];
                (void)h->vtable->invoke_method(h, m, obj, 1u, &av, nullptr, &eb);
            } else if (h->vtable->find_method(h, cls, mname.c_str(), 0u, &m) == PROSCENIA_SCRIPT_OK &&
                       m != PROSCENIA_VM_HANDLE_NULL) {
                (void)h->vtable->invoke_method(h, m, obj, 0u, nullptr, nullptr, &eb);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_set_active = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2) return PROSCENIA_SCRIPT_OK;
        void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
            h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
        }
        if (auto* nat = self->find_native_mut(cached)) {
            const bool was_active = is_go_hierarchy_active(nat);
            const bool new_self = (argv[1].as.b != 0);
            nat->active_self = new_self;
            const bool now_active = is_go_hierarchy_active(nat);
            if (!was_active && now_active && !nat->is_prefab_template) {
                // Match Unity GameObject.SetActive(true): invoke Awake/OnEnable synchronously
                // when a GameObject becomes active in the hierarchy (only if scene behaviours
                // have already begun initial wake, or safe unconditionally since flags guard
                // against duplicate calls).
                wake_go_subtree_on_activate(h, nat, 0);
            } else if (was_active && !now_active) {
                disable_go_subtree_on_deactivate(h, nat, 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto go_get_active = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool active = true;
        if (self && h && argc >= 1) {
            void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
            }
            if (const auto* nat = self->find_native(cached)) {
                active = nat->active_self;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = active ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto tr_set_parent = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2) return PROSCENIA_SCRIPT_OK;
        auto get_nat = [&](const proscenia_value_t& v) -> NativeAssetObject* {
            void* cached = (v.kind == PROSCENIA_VAL_PTR) ? v.as.ptr : nullptr;
            if (!cached && v.kind == PROSCENIA_VAL_OBJECT && v.as.obj && h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, v.as.obj, "m_CachedPtr", &cached);
            }
            return self->find_native_mut(cached);
        };
        NativeAssetObject* child = get_nat(argv[0]);
        NativeAssetObject* new_parent = get_nat(argv[1]);
        if (child && child != new_parent) {
            if (child->parent) {
                auto& siblings = child->parent->children;
                siblings.erase(std::remove(siblings.begin(), siblings.end(), child), siblings.end());
            }
            child->parent = new_parent;
            if (new_parent) {
                new_parent->children.push_back(child);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    struct RectTransformHelper {
        static Vec2 calc_size(const UnityObjectBridge* self, const NativeAssetObject* tr,
                              int depth = 0) {
            if (!self || !tr || depth > 24) {
                return Vec2{self ? static_cast<float>(self->screen_width_) : 1280.0f,
                            self ? static_cast<float>(self->screen_height_) : 720.0f};
            }
            bool is_root_canvas = false;
            if (tr->owner_go) {
                for (const auto* c : tr->owner_go->components) {
                    if (c && c->class_id == 223 && c->enabled) {
                        is_root_canvas = true;
                        break;
                    }
                }
            }
            if (is_root_canvas && !tr->parent) {
                float rw = static_cast<float>(self->screen_width_);
                float rh = static_cast<float>(self->screen_height_);
                for (const auto* c : tr->owner_go->components) {
                    if (c && c->class_id == 114 && c->enabled && c->canvas_scale_mode == 1 &&
                        c->canvas_ref_resolution.x > 1.0f && c->canvas_ref_resolution.y > 1.0f) {
                        const float lw = std::log2(rw / c->canvas_ref_resolution.x);
                        const float lh = std::log2(rh / c->canvas_ref_resolution.y);
                        const float sc = std::pow(2.0f, lw * (1.0f - c->canvas_match_wh) +
                                                            lh * c->canvas_match_wh);
                        if (sc > 0.01f) {
                            rw /= sc;
                            rh /= sc;
                        }
                        break;
                    }
                }
                return Vec2{rw, rh};
            }
            const Vec2 p = tr->parent ? calc_size(self, tr->parent, depth + 1)
                                      : Vec2{static_cast<float>(self->screen_width_),
                                             static_cast<float>(self->screen_height_)};
            const float w = (tr->anchor_max.x - tr->anchor_min.x) * p.x + tr->size_delta.x;
            const float h = (tr->anchor_max.y - tr->anchor_min.y) * p.y + tr->size_delta.y;
            return Vec2{std::max(0.0f, w), std::max(0.0f, h)};
        }

        // Anchor reference offset in parent local space (Unity Y-up, origin at parent pivot).
        static Vec2 calc_anchor_ref(const UnityObjectBridge* self, const NativeAssetObject* tr) {
            if (!self || !tr || tr->class_id != 224 || !tr->parent ||
                tr->parent->class_id != 224) {
                return Vec2{0.0f, 0.0f};
            }
            const Vec2 psz = calc_size(self, tr->parent, 0);
            const Vec2 pp = tr->parent->pivot;
            return Vec2{
                (tr->anchor_min.x + (tr->anchor_max.x - tr->anchor_min.x) * tr->pivot.x - pp.x) *
                    psz.x,
                (tr->anchor_min.y + (tr->anchor_max.y - tr->anchor_min.y) * tr->pivot.y - pp.y) *
                    psz.y,
            };
        }
    };
    auto rt_point_in_rect = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 0;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !out_res || argc < 2 || argv[0].kind != PROSCENIA_VAL_PTR || !argv[0].as.ptr ||
            argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        Vec2 sp{};
        std::memcpy(&sp, argv[0].as.ptr, sizeof(Vec2));
        const NativeAssetObject* rt = self->find_native(argv[1].as.ptr);
        if (!rt || rt->class_id != 224) {
            return PROSCENIA_SCRIPT_OK;
        }
        Vec4 offset{};
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memcpy(&offset, argv[3].as.ptr, sizeof(Vec4));
        }
        std::vector<const NativeAssetObject*> chain;
        for (const NativeAssetObject* cur = rt; cur && chain.size() < 32; cur = cur->parent) {
            chain.push_back(cur);
        }
        const NativeAssetObject* root = chain.back();
        const Vec2 root_sz = RectTransformHelper::calc_size(self, root, 0);
        const float sw = static_cast<float>(self->screen_width_ > 0 ? self->screen_width_ : 1280);
        const float sh = static_cast<float>(self->screen_height_ > 0 ? self->screen_height_ : 720);
        const float sx = (root_sz.x > 1e-3f) ? (sw / root_sz.x) : 1.0f;
        const float sy = (root_sz.y > 1e-3f) ? (sh / root_sz.y) : 1.0f;
        // Origin at bottom-left of screen in canvas-logical units.
        Vec2 pivot_pos{root_sz.x * root->pivot.x, root_sz.y * root->pivot.y};
        for (size_t i = chain.size() - 1; i > 0; --i) {
            const NativeAssetObject* ch = chain[i - 1];
            const Vec2 aref = RectTransformHelper::calc_anchor_ref(self, ch);
            pivot_pos.x += aref.x + ch->anchored_position.x;
            pivot_pos.y += aref.y + ch->anchored_position.y;
        }
        const Vec2 sz = RectTransformHelper::calc_size(self, rt, 0);
        const float min_x = (pivot_pos.x - sz.x * rt->pivot.x + offset.x) * sx;
        const float min_y = (pivot_pos.y - sz.y * rt->pivot.y + offset.y) * sy;
        const float max_x = (pivot_pos.x + sz.x * (1.0f - rt->pivot.x) - offset.z) * sx;
        const float max_y = (pivot_pos.y + sz.y * (1.0f - rt->pivot.y) - offset.w) * sy;
        out_res->as.b = (sp.x >= min_x && sp.x <= max_x && sp.y >= min_y && sp.y <= max_y) ? 1 : 0;
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_detach_children = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                for (auto* ch : nat->children) {
                    if (ch) ch->parent = nullptr;
                }
                nat->children.clear();
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_sibling_index = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t*,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* tr = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (tr->parent) {
                    auto& sibs = tr->parent->children;
                    auto it = std::find(sibs.begin(), sibs.end(), tr);
                    if (it != sibs.end()) {
                        sibs.erase(it);
                        const int32_t idx = std::max<int32_t>(0, argv[1].as.i32);
                        const size_t pos =
                            std::min<size_t>(static_cast<size_t>(idx), sibs.size());
                        sibs.insert(sibs.begin() + static_cast<std::ptrdiff_t>(pos), tr);
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_as_first_sibling = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* tr = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (tr->parent) {
                    auto& sibs = tr->parent->children;
                    auto it = std::find(sibs.begin(), sibs.end(), tr);
                    if (it != sibs.end()) {
                        sibs.erase(it);
                        sibs.insert(sibs.begin(), tr);
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_as_last_sibling = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* tr = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (tr->parent) {
                    auto& sibs = tr->parent->children;
                    auto it = std::find(sibs.begin(), sibs.end(), tr);
                    if (it != sibs.end()) {
                        sibs.erase(it);
                        sibs.push_back(tr);
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_local_pos = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            Vec3 pos{};
            bool ok = false;
            if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                std::memcpy(&pos, argv[1].as.ptr, sizeof(Vec3));
                ok = true;
            } else if (argv[1].kind == PROSCENIA_VAL_VEC3) {
                pos = Vec3{argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
                ok = true;
            }
            if (ok) {
                if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                    nat->local_position = pos;
                    if (nat->class_id == 224) {
                        const Vec2 aref = RectTransformHelper::calc_anchor_ref(self, nat);
                        nat->anchored_position.x = nat->local_position.x - aref.x;
                        nat->anchored_position.y = nat->local_position.y - aref.y;
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_local_pos = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            Vec3 pos = Vec3::zero();
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                pos = nat->local_position;
                if (nat->class_id == 224) {
                    const Vec2 aref = RectTransformHelper::calc_anchor_ref(self, nat);
                    pos.x = aref.x + nat->anchored_position.x;
                    pos.y = aref.y + nat->anchored_position.y;
                }
            }
            std::memcpy(argv[1].as.ptr, &pos, sizeof(Vec3));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_vec3 = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                std::memcpy(&nat->local_position, argv[1].as.ptr, sizeof(Vec3));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_vec3 = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
            const Vec3 pos = nat ? nat->local_position : Vec3::zero();
            std::memcpy(argv[1].as.ptr, &pos, sizeof(Vec3));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_quat = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                std::memcpy(&nat->local_rotation, argv[1].as.ptr, sizeof(Quat));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_quat = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
            const Quat rot = nat ? nat->local_rotation : Quat::identity();
            std::memcpy(argv[1].as.ptr, &rot, sizeof(Quat));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_scale = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                std::memcpy(&nat->local_scale, argv[1].as.ptr, sizeof(Vec3));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_scale = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
            const Vec3 sc = nat ? nat->local_scale : Vec3::one();
            std::memcpy(argv[1].as.ptr, &sc, sizeof(Vec3));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_lossy_scale = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc < 2 || argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        Vec3 sc = Vec3::one();
        if (self && h) {
            void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
            }
            const auto* cur = self->find_native(cached);
            if (cur && cur->class_id == 1) cur = cur->transform;
            int guard = 0;
            while (cur && guard++ < 256) {
                sc.x *= cur->local_scale.x;
                sc.y *= cur->local_scale.y;
                sc.z *= cur->local_scale.z;
                cur = cur->parent;
            }
        }
        std::memcpy(argv[1].as.ptr, &sc, sizeof(Vec3));
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_child_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t cnt = 0;
        if (self && argc >= 1) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                cnt = static_cast<int32_t>(nat->children.size());
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = cnt;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto tr_get_child_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 2 || !h->vtable->resolve_handle) return PROSCENIA_SCRIPT_OK;
        const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
        const int32_t idx = argv[1].as.i32;
        if (!nat || idx < 0 || static_cast<size_t>(idx) >= nat->children.size()) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* ch = nat->children[static_cast<size_t>(idx)];
        if (ch && ch->gc_handle != PROSCENIA_VM_HANDLE_NULL && out_res) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, ch->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_child = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 2 || argv[0].kind != PROSCENIA_VAL_PTR) return PROSCENIA_SCRIPT_OK;
        const auto* nat = self->find_native(argv[0].as.ptr);
        const int32_t idx = argv[1].as.i32;
        if (!nat || idx < 0 || static_cast<size_t>(idx) >= nat->children.size()) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* ch = nat->children[static_cast<size_t>(idx)];
        if (ch && ch->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr &&
            out_res) {
            void* ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, ch->gc_handle, &ptr) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto tr_get_sibling_index = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t idx = 0;
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR) {
            if (const auto* nat = self->find_native(argv[0].as.ptr); nat && nat->parent) {
                for (size_t i = 0; i < nat->parent->children.size(); ++i) {
                    if (nat->parent->children[i] == nat) {
                        idx = static_cast<int32_t>(i);
                        break;
                    }
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = idx;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto tr_get_root = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR) return PROSCENIA_SCRIPT_OK;
        const auto* cur = self->find_native(argv[0].as.ptr);
        int guard = 0;
        while (cur && cur->parent && guard++ < 256) {
            cur = cur->parent;
        }
        if (cur && cur->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr &&
            out_res) {
            void* ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, cur->gc_handle, &ptr) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    struct TransformFindHelper {
        static const NativeAssetObject* find(const UnityObjectBridge* self,
                                             proscenia_script_host_t* h, uint32_t argc,
                                             const proscenia_value_t* argv) {
            if (!self || !h || argc < 2) return nullptr;
            void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
            }
            const auto* cur = self->find_native(cached);
            if (cur && cur->class_id == 1) cur = cur->transform;
            if (!cur) return nullptr;

            std::u16string path;
            if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                const auto* span = static_cast<const ManagedSpanWrapper*>(argv[1].as.ptr);
                if (span->begin && span->length > 0) {
                    const auto* u16 = static_cast<const char16_t*>(span->begin);
                    path.assign(u16, u16 + static_cast<size_t>(span->length));
                }
            } else if (argv[1].kind == PROSCENIA_VAL_UTF8_VIEW && argv[1].as.utf8.data &&
                       argv[1].as.utf8.length > 0) {
                path = utf8_to_utf16_basic(
                    std::string_view(argv[1].as.utf8.data, argv[1].as.utf8.length));
            }
            const bool active_only =
                (argc >= 3 && (argv[2].kind == PROSCENIA_VAL_BOOL ? argv[2].as.b != 0
                                                               : argv[2].as.i32 != 0));
            return UnityObjectBridge::find_relative_transform(cur, path, active_only);
        }
    };

    auto tr_find_relative_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        const auto* found = TransformFindHelper::find(self, h, argc, argv);
        if (found && found->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr &&
            out_res) {
            void* ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, found->gc_handle, &ptr) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto tr_find_relative_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        const auto* found = TransformFindHelper::find(self, h, argc, argv);
        if (found && found->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->resolve_handle &&
            out_res) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, found->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto tr_get_world_to_local = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc < 2 || argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        float m[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h) {
            void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
            }
            const auto* tr = self->find_native(cached);
            if (tr && tr->class_id == 1) tr = tr->transform;
            float wx = 0.0f, wy = 0.0f, wz = 0.0f, sx = 1.0f, sy = 1.0f, sz = 1.0f;
            for (int d = 0; tr && d < 32; ++d) {
                wx = wx * tr->local_scale.x + tr->local_position.x;
                wy = wy * tr->local_scale.y + tr->local_position.y;
                wz = wz * tr->local_scale.z + tr->local_position.z;
                sx *= tr->local_scale.x;
                sy *= tr->local_scale.y;
                sz *= tr->local_scale.z;
                tr = tr->parent;
            }
            const float ix = (std::fabs(sx) > 1e-6f) ? (1.0f / sx) : 1.0f;
            const float iy = (std::fabs(sy) > 1e-6f) ? (1.0f / sy) : 1.0f;
            const float iz = (std::fabs(sz) > 1e-6f) ? (1.0f / sz) : 1.0f;
            m[0] = ix;
            m[5] = iy;
            m[10] = iz;
            m[12] = -wx * ix;
            m[13] = -wy * iy;
            m[14] = -wz * iz;
        }
        std::memcpy(argv[1].as.ptr, m, sizeof(m));
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_inverse_transform_point = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                         const proscenia_value_t* argv, proscenia_value_t*,
                                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc < 3 || argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr ||
            argv[2].kind != PROSCENIA_VAL_PTR || !argv[2].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        Vec3 pt{};
        std::memcpy(&pt, argv[1].as.ptr, sizeof(pt));
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h) {
            void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
            }
            const auto* tr = self->find_native(cached);
            if (tr && tr->class_id == 1) tr = tr->transform;
            float wx = 0.0f, wy = 0.0f, wz = 0.0f, sx = 1.0f, sy = 1.0f, sz = 1.0f;
            for (int d = 0; tr && d < 32; ++d) {
                wx = wx * tr->local_scale.x + tr->local_position.x;
                wy = wy * tr->local_scale.y + tr->local_position.y;
                wz = wz * tr->local_scale.z + tr->local_position.z;
                sx *= tr->local_scale.x;
                sy *= tr->local_scale.y;
                sz *= tr->local_scale.z;
                tr = tr->parent;
            }
            pt.x = (std::fabs(sx) > 1e-6f) ? ((pt.x - wx) / sx) : (pt.x - wx);
            pt.y = (std::fabs(sy) > 1e-6f) ? ((pt.y - wy) / sy) : (pt.y - wy);
            pt.z = (std::fabs(sz) > 1e-6f) ? ((pt.z - wz) / sz) : (pt.z - wz);
        }
        std::memcpy(argv[2].as.ptr, &pt, sizeof(pt));
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_transform_point = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc < 3 || argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr ||
            argv[2].kind != PROSCENIA_VAL_PTR || !argv[2].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        Vec3 pt{};
        std::memcpy(&pt, argv[1].as.ptr, sizeof(pt));
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h) {
            void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
            }
            const auto* tr = self->find_native(cached);
            if (tr && tr->class_id == 1) tr = tr->transform;
            for (int d = 0; tr && d < 32; ++d) {
                pt.x = pt.x * tr->local_scale.x + tr->local_position.x;
                pt.y = pt.y * tr->local_scale.y + tr->local_position.y;
                pt.z = pt.z * tr->local_scale.z + tr->local_position.z;
                tr = tr->parent;
            }
        }
        std::memcpy(argv[2].as.ptr, &pt, sizeof(pt));
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_local_to_world = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc < 2 || argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        // Column-major 4x4 matrix (UnityEngine.Matrix4x4).
        float m[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h) {
            void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
            }
            const auto* tr = self->find_native(cached);
            if (tr && tr->class_id == 1) tr = tr->transform;
            float wx = 0.0f, wy = 0.0f, wz = 0.0f, sx = 1.0f, sy = 1.0f, sz = 1.0f;
            for (int d = 0; tr && d < 32; ++d) {
                wx = wx * tr->local_scale.x + tr->local_position.x;
                wy = wy * tr->local_scale.y + tr->local_position.y;
                wz = wz * tr->local_scale.z + tr->local_position.z;
                sx *= tr->local_scale.x;
                sy *= tr->local_scale.y;
                sz *= tr->local_scale.z;
                tr = tr->parent;
            }
            m[0] = (std::fabs(sx) > 1e-6f) ? sx : 1.0f;
            m[5] = (std::fabs(sy) > 1e-6f) ? sy : 1.0f;
            m[10] = (std::fabs(sz) > 1e-6f) ? sz : 1.0f;
            m[12] = wx;
            m[13] = wy;
            m[14] = wz;
        }
        std::memcpy(argv[1].as.ptr, m, sizeof(m));
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_is_child_of = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        uint8_t is_child = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        auto extract_nat = [&](const proscenia_value_t& v) -> const NativeAssetObject* {
            void* p = (v.kind == PROSCENIA_VAL_PTR) ? v.as.ptr : nullptr;
            if (!p && v.kind == PROSCENIA_VAL_OBJECT && v.as.obj != PROSCENIA_VM_HANDLE_NULL && h &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, v.as.obj, "m_CachedPtr", &p);
            }
            return (self && p) ? self->find_native(p) : nullptr;
        };
        if (self && argc >= 2) {
            const NativeAssetObject* cur = extract_nat(argv[0]);
            const NativeAssetObject* target = extract_nat(argv[1]);
            if (cur && cur->class_id == 1) cur = cur->transform;
            if (target && target->class_id == 1) target = target->transform;
            for (int depth = 0; cur && target && depth < 64; ++depth) {
                if (cur == target) {
                    is_child = 1;
                    break;
                }
                cur = cur->parent;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = is_child;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct CanvasIcallHelper {
        static NativeAssetObject* extract_nat(UnityObjectBridge* self, proscenia_script_host_t* h,
                                              const proscenia_value_t& v) {
            if (!self) return nullptr;
            void* p = (v.kind == PROSCENIA_VAL_PTR) ? v.as.ptr : nullptr;
            if (!p && v.kind == PROSCENIA_VAL_OBJECT && v.as.obj != PROSCENIA_VM_HANDLE_NULL && h &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, v.as.obj, "m_CachedPtr", &p);
            }
            return p ? self->find_native_mut(p) : nullptr;
        }
    };
    auto canvas_get_sorting_order = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t ord = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                ord = nat->canvas_sorting_order;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = ord;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_set_sorting_order = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t*,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                nat->canvas_sorting_order = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_sorting_layer_id = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t lid = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                lid = nat->canvas_sorting_layer_id;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = lid;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_set_sorting_layer_id = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t*,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                nat->canvas_sorting_layer_id = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_additional_shader_channels = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                                    const proscenia_value_t* argv,
                                                    proscenia_value_t* out_res,
                                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t ch = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                ch = nat->canvas_additional_shader_channels;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = ch;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_set_additional_shader_channels = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                                    const proscenia_value_t* argv, proscenia_value_t*,
                                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                nat->canvas_additional_shader_channels = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_override_sorting = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        uint8_t ov = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                ov = nat->canvas_override_sorting ? 1u : 0u;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = ov;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_set_override_sorting = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t*,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                const bool val = (argv[1].kind == PROSCENIA_VAL_BOOL)
                                     ? (argv[1].as.b != 0)
                                     : (argv[1].as.i32 != 0);
                nat->canvas_override_sorting = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_is_root = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        uint8_t is_root = 1;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0]);
            const auto* go = nat ? (nat->class_id == 1 ? nat : nat->owner_go) : nullptr;
            const auto* cur = (go && go->transform) ? go->transform->parent : nullptr;
            for (int depth = 0; cur && depth < 64; ++depth) {
                if (cur->owner_go) {
                    for (const auto* c : cur->owner_go->components) {
                        if (c && c->class_id == 223) {
                            is_root = 0;
                            break;
                        }
                    }
                    if (!is_root) break;
                }
                cur = cur->parent;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = is_root;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_root = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0]);
        if (!nat) return PROSCENIA_SCRIPT_OK;
        const NativeAssetObject* root = nat;
        const auto* go = (nat->class_id == 1) ? nat : nat->owner_go;
        const auto* cur = (go && go->transform) ? go->transform->parent : nullptr;
        for (int depth = 0; cur && depth < 64; ++depth) {
            if (cur->owner_go) {
                for (const auto* c : cur->owner_go->components) {
                    if (c && c->class_id == 223) {
                        root = c;
                        break;
                    }
                }
            }
            cur = cur->parent;
        }
        if (root && root->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr &&
            out_res) {
            void* ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, root->gc_handle, &ptr) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_parent_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
        const auto* p = nat ? nat->parent : nullptr;
        if (p && p->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->resolve_handle && out_res) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, p->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_parent_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR) return PROSCENIA_SCRIPT_OK;
        const auto* nat = self->find_native(argv[0].as.ptr);
        const auto* p = nat ? nat->parent : nullptr;
        if (p && p->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr &&
            out_res) {
            void* ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, p->gc_handle, &ptr) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto profiler_create_marker = [](void*, proscenia_script_host_t*, uint32_t,
                                     const proscenia_value_t*, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        static uint8_t kDummyMarker[64] = {};
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = kDummyMarker;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto profiler_recorder_create = [](void*, proscenia_script_host_t*, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t*,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            uint64_t h = 1u;
            std::memcpy(argv[3].as.ptr, &h, sizeof(h));
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto shader_name_to_id = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t id = 0;
        if (self && argc >= 1) {
            std::string key;
            if (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
                key.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
            } else if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
                if (span->begin && span->length > 0) {
                    const auto* u16 = static_cast<const char16_t*>(span->begin);
                    key.reserve(static_cast<size_t>(span->length));
                    for (int32_t i = 0; i < span->length; ++i) {
                        const uint16_t c = static_cast<uint16_t>(u16[i]);
                        key.push_back(c < 0x80u ? static_cast<char>(c) : '?');
                    }
                }
            }
            id = self->intern_shader_prop_id(key);
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = id;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    struct RectOffsetData {
        int32_t left = 0, right = 0, top = 0, bottom = 0;
    };
    auto rect_offset_create = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                 proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = new RectOffsetData{};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_destroy = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            delete static_cast<RectOffsetData*>(argv[0].as.ptr);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_get_l = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        const int32_t v = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr)
                              ? static_cast<const RectOffsetData*>(argv[0].as.ptr)->left
                              : 0;
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = v; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_set_l = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            static_cast<RectOffsetData*>(argv[0].as.ptr)->left = argv[1].as.i32;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_get_r = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        const int32_t v = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr)
                              ? static_cast<const RectOffsetData*>(argv[0].as.ptr)->right
                              : 0;
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = v; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_set_r = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            static_cast<RectOffsetData*>(argv[0].as.ptr)->right = argv[1].as.i32;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_get_t = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        const int32_t v = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr)
                              ? static_cast<const RectOffsetData*>(argv[0].as.ptr)->top
                              : 0;
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = v; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_set_t = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            static_cast<RectOffsetData*>(argv[0].as.ptr)->top = argv[1].as.i32;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_get_b = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        const int32_t v = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr)
                              ? static_cast<const RectOffsetData*>(argv[0].as.ptr)->bottom
                              : 0;
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = v; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_set_b = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            static_cast<RectOffsetData*>(argv[0].as.ptr)->bottom = argv[1].as.i32;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_get_h = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t v = 0;
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            const auto* ro = static_cast<const RectOffsetData*>(argv[0].as.ptr);
            v = ro->left + ro->right;
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = v; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_get_v = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t v = 0;
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            const auto* ro = static_cast<const RectOffsetData*>(argv[0].as.ptr);
            v = ro->top + ro->bottom;
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = v; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_add_rem = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr &&
            argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, argv[1].as.ptr, sizeof(float) * 4u);
        }
        return PROSCENIA_SCRIPT_OK;
    };

    struct GUIStyleData {
        std::u16string raw_name;
        int32_t font_size = 12;
        int32_t alignment = 0;
        RectOffsetData rect_offsets[4]{};
        uint64_t style_states[8]{};
    };
    auto guistyle_create = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = new GUIStyleData{};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto guistyle_destroy = [](void*, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            delete static_cast<GUIStyleData*>(argv[0].as.ptr);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto guistyle_get_name = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[1].as.ptr);
            if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                const auto* st = static_cast<const GUIStyleData*>(argv[0].as.ptr);
                span->begin = st->raw_name.data();
                span->length = static_cast<int32_t>(st->raw_name.size());
            } else {
                span->begin = nullptr;
                span->length = 0;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto guistyle_set_name = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
            argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            auto* st = static_cast<GUIStyleData*>(argv[0].as.ptr);
            const auto* span = static_cast<const ManagedSpanWrapper*>(argv[1].as.ptr);
            if (span->begin && span->length > 0) {
                const auto* u16 = static_cast<const char16_t*>(span->begin);
                st->raw_name.assign(u16, u16 + static_cast<size_t>(span->length));
            } else {
                st->raw_name.clear();
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto guistyle_get_ro_ptr = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        void* p = nullptr;
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* st = static_cast<GUIStyleData*>(argv[0].as.ptr);
            const int32_t idx = (argv[1].as.i32 >= 0 && argv[1].as.i32 < 4) ? argv[1].as.i32 : 0;
            p = &st->rect_offsets[idx];
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_PTR; out_res->as.ptr = p; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto guistyle_get_ss_ptr = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        void* p = nullptr;
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* st = static_cast<GUIStyleData*>(argv[0].as.ptr);
            const int32_t idx = (argv[1].as.i32 >= 0 && argv[1].as.i32 < 8) ? argv[1].as.i32 : 0;
            p = &st->style_states[idx];
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_PTR; out_res->as.ptr = p; }
        return PROSCENIA_SCRIPT_OK;
    };

    auto tex2d_set_all_pixels32 = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 || argv[1].kind != PROSCENIA_VAL_OBJECT ||
            argv[1].as.obj == PROSCENIA_VM_HANDLE_NULL || !h->vtable->get_array_data) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!tex || tex->rt_width <= 0 || tex->rt_height <= 0) return PROSCENIA_SCRIPT_OK;
        const void* data = nullptr;
        size_t len = 0, esz = 0;
        if (h->vtable->get_array_data(h, argv[1].as.obj, &data, &len, &esz) == PROSCENIA_SCRIPT_OK &&
            data && esz == 4u && len > 0) {
            const size_t expected =
                static_cast<size_t>(tex->rt_width) * static_cast<size_t>(tex->rt_height) * 4u;
            const size_t copy_bytes = std::min(expected, len * 4u);
            tex->runtime_rgba.resize(expected, 0u);
            // Unity Texture2D pixel arrays are bottom-to-top; flip rows to top-down RGBA8.
            const size_t row_bytes = static_cast<size_t>(tex->rt_width) * 4u;
            const auto* src = static_cast<const uint8_t*>(data);
            const size_t rows = std::min(static_cast<size_t>(tex->rt_height), copy_bytes / row_bytes);
            for (size_t y = 0; y < rows; ++y) {
                const size_t dst_y = static_cast<size_t>(tex->rt_height) - 1u - y;
                std::memcpy(tex->runtime_rgba.data() + dst_y * row_bytes, src + y * row_bytes,
                            row_bytes);
            }
            tex->runtime_rgba_bottom_up = false;
            ++tex->runtime_tex_gen;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto image_conversion_load_image = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        bool ok = false;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && self->image_decode_cb_ && argc >= 2 &&
            argv[1].kind == PROSCENIA_VAL_OBJECT && argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL &&
            h->vtable->get_array_data) {
            auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]));
            const void* data = nullptr;
            size_t len = 0, esz = 0;
            if (tex &&
                h->vtable->get_array_data(h, argv[1].as.obj, &data, &len, &esz) ==
                    PROSCENIA_SCRIPT_OK &&
                data && len > 0 && esz == 1u) {
                uint32_t w = 0, ht = 0;
                std::vector<uint8_t> rgba;
                if (self->image_decode_cb_(static_cast<const uint8_t*>(data), len, w, ht, rgba) &&
                    w > 0 && ht > 0 && rgba.size() == static_cast<size_t>(w) * ht * 4u) {
                    tex->rt_width = static_cast<int32_t>(w);
                    tex->rt_height = static_cast<int32_t>(ht);
                    tex->runtime_rgba = std::move(rgba);
                    tex->runtime_rgba_bottom_up = false;
                    ++tex->runtime_tex_gen;
                    ok = true;
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = ok ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_apply = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (auto* self = static_cast<UnityObjectBridge*>(ud); self && argc >= 1) {
            if (auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                ++tex->runtime_tex_gen;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_target_tex_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !out_res || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* cam = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!cam) return PROSCENIA_SCRIPT_OK;
        if (!cam->cam_target_texture && h->vtable->create_object) {
            const auto cls_rt =
                self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "RenderTexture");
            if (cls_rt != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t rt_obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_object(h, cls_rt, &rt_obj, out_err) == PROSCENIA_SCRIPT_OK &&
                    rt_obj != PROSCENIA_VM_HANDLE_NULL) {
                    auto* rt_nat = self->attach_native(h, rt_obj, 84, "CameraTargetRT");
                    rt_nat->rt_width = 1280;
                    rt_nat->rt_height = 720;
                    cam->cam_target_texture = rt_nat;
                }
            }
        }
        if (cam->cam_target_texture &&
            cam->cam_target_texture->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, cam->cam_target_texture->gc_handle, &obj) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_target_tex = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* cam = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                cam->cam_target_texture = self->find_native_mut(extract_native_ptr(h, argv[1]));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_get_ppu = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        float ppu = 100.0f;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                ppu = n->sprite_pixels_to_units > 0.0f ? n->sprite_pixels_to_units : 100.0f;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = ppu;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_create_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 8 || !h->vtable->create_object ||
            self->cls_sprite_ == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]));
        proscenia_vm_object_t sp_obj = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object(h, self->cls_sprite_, &sp_obj, out_err) != PROSCENIA_SCRIPT_OK ||
            sp_obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* sp = self->attach_native(h, sp_obj, 213, tex ? tex->name_utf8 : "RuntimeSprite");
        if (sp) {
            sp->sprite_texture = tex;
            if (tex) {
                sp->sprite_tex_file_key = tex->file_key;
                sp->sprite_tex_path_id = tex->path_id;
                sp->sprite_tex_w = tex->rt_width > 0 ? static_cast<uint32_t>(tex->rt_width) : 0u;
                sp->sprite_tex_h = tex->rt_height > 0 ? static_cast<uint32_t>(tex->rt_height) : 0u;
            }
            if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                std::memcpy(&sp->sprite_rect, argv[1].as.ptr, sizeof(Rect));
            }
            if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                std::memcpy(&sp->sprite_pivot, argv[2].as.ptr, sizeof(Vec2));
            }
            if (argv[3].kind == PROSCENIA_VAL_F32) {
                sp->sprite_pixels_to_units = argv[3].as.f32;
            }
            if (argv[6].kind == PROSCENIA_VAL_PTR && argv[6].as.ptr) {
                std::memcpy(&sp->sprite_border, argv[6].as.ptr, sizeof(Vec4));
            }
        }
        if (out_res) out_res->as.obj = sp_obj;
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_get_writable_image_data = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!tex || tex->rt_width <= 0 || tex->rt_height <= 0) return PROSCENIA_SCRIPT_OK;
        const size_t sz =
            static_cast<size_t>(tex->rt_width) * static_cast<size_t>(tex->rt_height) * 4u;
        if (tex->runtime_rgba.size() != sz) {
            tex->runtime_rgba.assign(sz, 0u);
        }
        // Unity GetWritableImageData/GetRawTextureData expose bottom-to-top rows.
        tex->runtime_rgba_bottom_up = true;
        ++tex->runtime_tex_gen;
        if (out_res) out_res->as.ptr = tex->runtime_rgba.data();
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_get_raw_image_data_size = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        uint64_t sz = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1) {
            if (const auto* tex = self->find_native(extract_native_ptr(h, argv[0]));
                tex && tex->rt_width > 0 && tex->rt_height > 0) {
                sz = static_cast<uint64_t>(tex->rt_width) *
                     static_cast<uint64_t>(tex->rt_height) * 4u;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_U64;
            out_res->as.u64 = sz;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_resize_impl = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        bool ok = false;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 3) {
            if (auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (argv[1].kind == PROSCENIA_VAL_I32 && argv[1].as.i32 > 0) {
                    tex->rt_width = argv[1].as.i32;
                }
                if (argv[2].kind == PROSCENIA_VAL_I32 && argv[2].as.i32 > 0) {
                    tex->rt_height = argv[2].as.i32;
                }
                tex->runtime_rgba.clear();
                ++tex->runtime_tex_gen;
                ok = true;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = ok ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_internal_create = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 3 && argv[0].kind == PROSCENIA_VAL_OBJECT &&
            argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL) {
            auto* nat = self->attach_native(h, argv[0].as.obj, 28, "RuntimeTexture2D");
            if (nat) {
                nat->rt_width = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 4;
                nat->rt_height = (argv[2].kind == PROSCENIA_VAL_I32) ? argv[2].as.i32 : 4;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_builtin_obj = [](void* ud, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
                                proscenia_value_t* out_res,
                                proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->create_object || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (self->builtin_white_tex_gc_ == PROSCENIA_VM_HANDLE_NULL) {
            const auto cls_t2d =
                self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Texture2D");
            if (cls_t2d != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_object(h, cls_t2d, &obj, out_err) == PROSCENIA_SCRIPT_OK &&
                    obj != PROSCENIA_VM_HANDLE_NULL) {
                    NativeAssetObject* w = self->attach_native(h, obj, 28, "UnityWhite");
                    w->rt_width = 4;
                    w->rt_height = 4;
                    self->builtin_white_tex_gc_ = w->gc_handle;
                }
            }
        }
        if (self->builtin_white_tex_gc_ != PROSCENIA_VM_HANDLE_NULL && out_res) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, self->builtin_white_tex_gc_, &obj) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_builtin = [](void* ud, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
                            proscenia_value_t* out_res,
                            proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->create_object || !h->vtable->get_gc_handle_intptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (self->builtin_white_tex_gc_ == PROSCENIA_VM_HANDLE_NULL) {
            const auto cls_t2d =
                self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Texture2D");
            if (cls_t2d != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_object(h, cls_t2d, &obj, out_err) == PROSCENIA_SCRIPT_OK &&
                    obj != PROSCENIA_VM_HANDLE_NULL) {
                    NativeAssetObject* w = self->attach_native(h, obj, 28, "UnityWhite");
                    w->rt_width = 4;
                    w->rt_height = 4;
                    self->builtin_white_tex_gc_ = w->gc_handle;
                }
            }
        }
        if (self->builtin_white_tex_gc_ != PROSCENIA_VM_HANDLE_NULL && out_res) {
            void* ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, self->builtin_white_tex_gc_, &ptr) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto guistylestate_init = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                 proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = new uint64_t[4]{};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto guistylestate_cleanup = [](void*, proscenia_script_host_t*, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            delete[] static_cast<uint64_t*>(argv[0].as.ptr);
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto event_internal_create = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                    proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = new uint64_t[16]{};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto event_internal_destroy = [](void*, proscenia_script_host_t*, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            delete[] static_cast<uint64_t*>(argv[0].as.ptr);
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto mat_compute_crc = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t crc = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            void* p = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!p && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj && h &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &p);
            }
            if (const auto* nat = p ? self->find_native(p) : nullptr) {
                crc = nat->instance_id;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = crc;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_get_color = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            Color out{1.0f, 1.0f, 1.0f, 1.0f};
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                const auto* mat = self->find_native(argv[0].as.ptr);
                const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
                if (auto it = self->material_colors_.find(mat); it != self->material_colors_.end()) {
                    for (const auto& kv : it->second) {
                        if (kv.first == name_id) {
                            out = kv.second;
                            break;
                        }
                    }
                }
            }
            std::memcpy(argv[2].as.ptr, &out, sizeof(out));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_set_color = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 3 || argv[0].kind != PROSCENIA_VAL_PTR || !argv[0].as.ptr ||
            argv[2].kind != PROSCENIA_VAL_PTR || !argv[2].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* mat = self->find_native(argv[0].as.ptr);
        if (!mat) return PROSCENIA_SCRIPT_OK;
        const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        Color col{};
        std::memcpy(&col, argv[2].as.ptr, sizeof(col));
        auto& slots = self->material_colors_[mat];
        bool found = false;
        for (auto& kv : slots) {
            if (kv.first == name_id) { kv.second = col; found = true; break; }
        }
        if (!found) slots.emplace_back(name_id, col);
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_set_float = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 3 || argv[0].kind != PROSCENIA_VAL_PTR || !argv[0].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* mat = self->find_native(argv[0].as.ptr);
        if (!mat) return PROSCENIA_SCRIPT_OK;
        const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        const float val = (argv[2].kind == PROSCENIA_VAL_F32) ? argv[2].as.f32 : 0.0f;
        auto& slots = self->material_floats_[mat];
        bool found = false;
        for (auto& kv : slots) {
            if (kv.first == name_id) { kv.second = val; found = true; break; }
        }
        if (!found) slots.emplace_back(name_id, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_get_float = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        float val = 0.0f;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            const auto* mat = self->find_native(argv[0].as.ptr);
            const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
            if (auto it = self->material_floats_.find(mat); it != self->material_floats_.end()) {
                for (const auto& kv : it->second) {
                    if (kv.first == name_id) { val = kv.second; break; }
                }
            }
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = val; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_set_int = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 3 || argv[0].kind != PROSCENIA_VAL_PTR || !argv[0].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* mat = self->find_native(argv[0].as.ptr);
        if (!mat) return PROSCENIA_SCRIPT_OK;
        const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        const int32_t val = argv[2].as.i32;
        auto& slots = self->material_ints_[mat];
        bool found = false;
        for (auto& kv : slots) {
            if (kv.first == name_id) { kv.second = val; found = true; break; }
        }
        if (!found) slots.emplace_back(name_id, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_get_int = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t val = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            const auto* mat = self->find_native(argv[0].as.ptr);
            const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
            if (auto it = self->material_ints_.find(mat); it != self->material_ints_.end()) {
                for (const auto& kv : it->second) {
                    if (kv.first == name_id) { val = kv.second; break; }
                }
            }
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = val; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_has_property = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        uint8_t has = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            const auto* mat = self->find_native(argv[0].as.ptr);
            int32_t pid = -1;
            if (argv[1].kind == PROSCENIA_VAL_I32) {
                pid = argv[1].as.i32;
            } else if (argv[1].kind == PROSCENIA_VAL_UTF8_VIEW && argv[1].as.utf8.data) {
                if (auto it = self->shader_prop_ids_.find(
                        std::string(argv[1].as.utf8.data, argv[1].as.utf8.length));
                    it != self->shader_prop_ids_.end()) {
                    pid = it->second;
                }
            }
            if (mat && pid > 0) {
                auto check = [&](const auto& map) {
                    if (auto it = map.find(mat); it != map.end()) {
                        for (const auto& kv : it->second) {
                            if (kv.first == pid) return true;
                        }
                    }
                    return false;
                };
                if (check(self->material_textures_) || check(self->material_floats_) ||
                    check(self->material_colors_) || check(self->material_ints_)) {
                    has = 1;
                }
            }
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = has; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_set_offset = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
        Vec2 v{};
        if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(&v, argv[2].as.ptr, sizeof(Vec2));
        } else if (argv[2].kind == PROSCENIA_VAL_VEC2) {
            v = Vec2{argv[2].as.v2.x, argv[2].as.v2.y};
        } else {
            return PROSCENIA_SCRIPT_OK;
        }
        if (const NativeAssetObject* mat = self->find_native(extract_native_ptr(h, argv[0]))) {
            const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
            auto& slots = self->material_tex_offsets_[mat];
            for (auto& kv : slots) {
                if (kv.first == name_id) {
                    kv.second = v;
                    return PROSCENIA_SCRIPT_OK;
                }
            }
            slots.emplace_back(name_id, v);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_set_scale = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
        Vec2 v{};
        if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(&v, argv[2].as.ptr, sizeof(Vec2));
        } else if (argv[2].kind == PROSCENIA_VAL_VEC2) {
            v = Vec2{argv[2].as.v2.x, argv[2].as.v2.y};
        } else {
            return PROSCENIA_SCRIPT_OK;
        }
        if (const NativeAssetObject* mat = self->find_native(extract_native_ptr(h, argv[0]))) {
            const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
            auto& slots = self->material_tex_scales_[mat];
            for (auto& kv : slots) {
                if (kv.first == name_id) {
                    kv.second = v;
                    return PROSCENIA_SCRIPT_OK;
                }
            }
            slots.emplace_back(name_id, v);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_get_offset = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            Vec2 out{0.0f, 0.0f};
            if (self) {
                if (const NativeAssetObject* mat =
                        self->find_native(extract_native_ptr(h, argv[0]))) {
                    const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
                    if (auto it = self->material_tex_offsets_.find(mat);
                        it != self->material_tex_offsets_.end()) {
                        for (const auto& kv : it->second) {
                            if (kv.first == name_id) {
                                out = kv.second;
                                break;
                            }
                        }
                    }
                }
            }
            std::memcpy(argv[2].as.ptr, &out, sizeof(Vec2));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_get_scale = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            Vec2 out{1.0f, 1.0f};
            if (self) {
                if (const NativeAssetObject* mat =
                        self->find_native(extract_native_ptr(h, argv[0]))) {
                    const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
                    if (auto it = self->material_tex_scales_.find(mat);
                        it != self->material_tex_scales_.end()) {
                        for (const auto& kv : it->second) {
                            if (kv.first == name_id) {
                                out = kv.second;
                                break;
                            }
                        }
                    }
                }
            }
            std::memcpy(argv[2].as.ptr, &out, sizeof(Vec2));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_minus_one_i32 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = -1; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_one_i32 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                           proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = 1; }
        return PROSCENIA_SCRIPT_OK;
    };

    auto mat_create = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_OBJECT &&
            argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL) {
            std::string mname = "Material";
            const NativeAssetObject* src_mat = nullptr;
            if (argc >= 2) {
                src_mat = self->find_native(extract_native_ptr(h, argv[1]));
                if (src_mat && src_mat->class_id == 21 && !src_mat->name_utf8.empty()) {
                    mname = src_mat->name_utf8;
                }
            }
            NativeAssetObject* dst_mat = self->attach_native(h, argv[0].as.obj, 21, mname);
            if (src_mat && src_mat->class_id == 21 && dst_mat) {
                if (auto it = self->material_textures_.find(src_mat);
                    it != self->material_textures_.end()) {
                    self->material_textures_[dst_mat] = it->second;
                }
                if (auto it = self->material_colors_.find(src_mat);
                    it != self->material_colors_.end()) {
                    self->material_colors_[dst_mat] = it->second;
                }
                if (auto it = self->material_floats_.find(src_mat);
                    it != self->material_floats_.end()) {
                    self->material_floats_[dst_mat] = it->second;
                }
                if (auto it = self->material_ints_.find(src_mat);
                    it != self->material_ints_.end()) {
                    self->material_ints_[dst_mat] = it->second;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto mpb_create_impl = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = new NativePropBlock();
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto mpb_destroy_impl = [](void*, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            delete static_cast<NativePropBlock*>(argv[0].as.ptr);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mpb_clear = [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
                        proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* mpb = static_cast<NativePropBlock*>(argv[0].as.ptr);
            mpb->floats.clear();
            mpb->ints.clear();
            mpb->colors.clear();
            mpb->textures.clear();
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mpb_set_float = [](void*, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* mpb = static_cast<NativePropBlock*>(argv[0].as.ptr);
            const int32_t pid = argv[1].as.i32;
            const float val = argv[2].as.f32;
            for (auto& kv : mpb->floats) {
                if (kv.first == pid) {
                    kv.second = val;
                    return PROSCENIA_SCRIPT_OK;
                }
            }
            mpb->floats.emplace_back(pid, val);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mpb_set_int = [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
                          proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* mpb = static_cast<NativePropBlock*>(argv[0].as.ptr);
            const int32_t pid = argv[1].as.i32;
            const int32_t val = argv[2].as.i32;
            for (auto& kv : mpb->ints) {
                if (kv.first == pid) {
                    kv.second = val;
                    return PROSCENIA_SCRIPT_OK;
                }
            }
            mpb->ints.emplace_back(pid, val);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mpb_set_color = [](void*, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
            argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            auto* mpb = static_cast<NativePropBlock*>(argv[0].as.ptr);
            const int32_t pid = argv[1].as.i32;
            Color col{};
            std::memcpy(&col, argv[2].as.ptr, sizeof(col));
            for (auto& kv : mpb->colors) {
                if (kv.first == pid) {
                    kv.second = col;
                    return PROSCENIA_SCRIPT_OK;
                }
            }
            mpb->colors.emplace_back(pid, col);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mpb_set_texture = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 3 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* mpb = static_cast<NativePropBlock*>(argv[0].as.ptr);
            const int32_t pid = argv[1].as.i32;
            const NativeAssetObject* tex =
                (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr)
                    ? self->find_native(argv[2].as.ptr)
                    : nullptr;
            for (auto& kv : mpb->textures) {
                if (kv.first == pid) {
                    kv.second = tex;
                    return PROSCENIA_SCRIPT_OK;
                }
            }
            mpb->textures.emplace_back(pid, tex);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_clear = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR) {
            if (auto* m = self->find_native(argv[0].as.ptr)) {
                auto& md = self->meshes_[m];
                md.positions.clear();
                md.uvs.clear();
                md.colors.clear();
                md.indices.clear();
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_set_channel = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->get_array_data || argc < 5 ||
            argv[4].kind != PROSCENIA_VAL_OBJECT ||
            argv[4].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* m = self->find_native(extract_native_ptr(h, argv[0]));
        if (!m) return PROSCENIA_SCRIPT_OK;
        const int32_t channel = argv[1].as.i32;
        const int32_t fmt = argv[2].as.i32;
        const int32_t dim = argv[3].as.i32;
        const void* raw = nullptr;
        size_t len = 0, esz = 0;
        if (h->vtable->get_array_data(h, argv[4].as.obj, &raw, &len, &esz) != PROSCENIA_SCRIPT_OK ||
            !raw || len == 0) {
            return PROSCENIA_SCRIPT_OK;
        }
        size_t start = 0;
        size_t count = len;
        if (argc >= 8 && argv[6].kind == PROSCENIA_VAL_I32 && argv[7].kind == PROSCENIA_VAL_I32) {
            if (argv[6].as.i32 > 0) start = static_cast<size_t>(argv[6].as.i32);
            if (argv[7].as.i32 >= 0) count = static_cast<size_t>(argv[7].as.i32);
            if (start > len) return PROSCENIA_SCRIPT_OK;
            if (count > len - start) count = len - start;
        }
        auto& md = self->meshes_[m];
        const auto* bytes = static_cast<const uint8_t*>(raw) + start * esz;
        if (channel == 0 && fmt == 0 && dim == 3 && esz == sizeof(Vec3)) {
            md.positions.resize(count);
            std::memcpy(md.positions.data(), bytes, count * sizeof(Vec3));
        } else if (channel == 4 && fmt == 0 && dim == 2 && esz == sizeof(Vec2)) {
            md.uvs.resize(count);
            std::memcpy(md.uvs.data(), bytes, count * sizeof(Vec2));
        } else if (channel == 3 && fmt == 0 && dim == 4 && esz == sizeof(Color)) {
            md.colors.resize(count);
            std::memcpy(md.colors.data(), bytes, count * sizeof(Color));
        } else if (channel == 3 && fmt == 2 && dim == 4 && esz == 4u) {
            md.colors.resize(count);
            for (size_t i = 0; i < count; ++i) {
                md.colors[i] = Color{static_cast<float>(bytes[i * 4 + 0]) / 255.0f,
                                     static_cast<float>(bytes[i * 4 + 1]) / 255.0f,
                                     static_cast<float>(bytes[i * 4 + 2]) / 255.0f,
                                     static_cast<float>(bytes[i * 4 + 3]) / 255.0f};
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_set_indices = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->get_array_data || argc < 4) {
            return PROSCENIA_SCRIPT_OK;
        }
        // Unity 6 passes (self, submesh, topology, dims/flags, array, start, count);
        // Unity 2018.x passes (self, submesh, topology, array, calculateBounds, baseVertex).
        uint32_t arr_idx = 4u;
        if (argc >= 5 && argv[4].kind == PROSCENIA_VAL_OBJECT &&
            argv[4].as.obj != PROSCENIA_VM_HANDLE_NULL) {
            arr_idx = 4u;
        } else if (argv[3].kind == PROSCENIA_VAL_OBJECT &&
                   argv[3].as.obj != PROSCENIA_VM_HANDLE_NULL) {
            arr_idx = 3u;
        } else {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* m = self->find_native(extract_native_ptr(h, argv[0]));
        if (!m) return PROSCENIA_SCRIPT_OK;
        const void* raw = nullptr;
        size_t len = 0, esz = 0;
        if (h->vtable->get_array_data(h, argv[arr_idx].as.obj, &raw, &len, &esz) !=
                PROSCENIA_SCRIPT_OK ||
            !raw) {
            return PROSCENIA_SCRIPT_OK;
        }
        size_t start = 0;
        size_t count = len;
        if (arr_idx == 4u && argc >= 7 && argv[5].kind == PROSCENIA_VAL_I32 &&
            argv[6].kind == PROSCENIA_VAL_I32) {
            if (argv[5].as.i32 > 0) start = static_cast<size_t>(argv[5].as.i32);
            if (argv[6].as.i32 >= 0) count = static_cast<size_t>(argv[6].as.i32);
            if (start > len) return PROSCENIA_SCRIPT_OK;
            if (count > len - start) count = len - start;
        }
        auto& md = self->meshes_[m];
        const auto* bytes = static_cast<const uint8_t*>(raw) + start * esz;
        md.indices.resize(count);
        if (esz == 2u) {
            const auto* s16 = reinterpret_cast<const uint16_t*>(bytes);
            for (size_t i = 0; i < count; ++i) md.indices[i] = static_cast<uint32_t>(s16[i]);
        } else if (esz == 4u) {
            std::memcpy(md.indices.data(), bytes, count * sizeof(uint32_t));
        } else {
            md.indices.clear();
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_get_vcount = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t vc = 0;
        if (self && argc >= 1) {
            if (const auto* md = self->get_mesh_data(self->find_native(extract_native_ptr(h, argv[0])))) {
                vc = static_cast<int32_t>(md->positions.size());
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = vc;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_get_icount = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t ic = 0;
        if (self && argc >= 1) {
            if (const auto* md = self->get_mesh_data(self->find_native(extract_native_ptr(h, argv[0])))) {
                ic = static_cast<int32_t>(md->indices.size());
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = ic;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mf_set_mesh = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* mf = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                mf->mesh_filter_mesh = self->find_native_mut(extract_native_ptr(h, argv[1]));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mf_get_mesh_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !out_res || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* mf = self->find_native_mut(extract_native_ptr(h, argv[0]));
        const auto* m = mf ? mf->mesh_filter_mesh : nullptr;
        if (!m && mf && self->cls_mesh_ != PROSCENIA_VM_HANDLE_NULL && h->vtable->create_object) {
            proscenia_vm_object_t mobj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object(h, self->cls_mesh_, &mobj, out_err) == PROSCENIA_SCRIPT_OK &&
                mobj != PROSCENIA_VM_HANDLE_NULL) {
                auto* mnat = self->attach_native(h, mobj, 43, "RuntimeMesh");
                mf->mesh_filter_mesh = mnat;
                m = mnat;
            }
        }
        if (m && m->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, m->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mf_get_mesh = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && out_res &&
            h->vtable->get_gc_handle_intptr) {
            const auto* mf = self->find_native(argv[0].as.ptr);
            const auto* m = mf ? mf->mesh_filter_mesh : nullptr;
            if (m && m->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                void* p = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, m->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                    out_res->as.ptr = p;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_set_material = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* r = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                auto* mat = self->find_native_mut(extract_native_ptr(h, argv[1]));
                r->renderer_materials.clear();
                if (mat) r->renderer_materials.push_back(mat);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_get_material_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !out_res || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* r = self->find_native_mut(extract_native_ptr(h, argv[0]));
        const auto* mat = self->get_renderer_material(r);
        if (!mat && r && self->cls_material_ != PROSCENIA_VM_HANDLE_NULL && h->vtable->create_object) {
            proscenia_vm_object_t mobj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object(h, self->cls_material_, &mobj, out_err) ==
                    PROSCENIA_SCRIPT_OK &&
                mobj != PROSCENIA_VM_HANDLE_NULL) {
                auto* mnat = self->attach_native(h, mobj, 21, "DefaultMaterial");
                r->renderer_materials.push_back(mnat);
                mat = mnat;
            }
        }
        if (mat && mat->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, mat->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_get_material = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && out_res &&
            h->vtable->get_gc_handle_intptr) {
            const auto* r = self->find_native(argv[0].as.ptr);
            const auto* mat = self->get_renderer_material(r);
            if (mat && mat->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                void* p = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, mat->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                    out_res->as.ptr = p;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_set_material_array = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->get_array_data || !h->vtable->get_field_ptr || argc < 2 ||
            argv[0].kind != PROSCENIA_VAL_PTR || argv[1].kind != PROSCENIA_VAL_OBJECT ||
            argv[1].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* r = self->find_native_mut(argv[0].as.ptr);
        if (!r) return PROSCENIA_SCRIPT_OK;
        const void* raw = nullptr;
        size_t len = 0, esz = 0;
        if (h->vtable->get_array_data(h, argv[1].as.obj, &raw, &len, &esz) != PROSCENIA_SCRIPT_OK ||
            !raw || esz != sizeof(void*)) {
            return PROSCENIA_SCRIPT_OK;
        }
        r->renderer_materials.clear();
        const auto* ptrs = static_cast<void* const*>(raw);
        for (size_t i = 0; i < len; ++i) {
            if (!ptrs[i]) {
                r->renderer_materials.push_back(nullptr);
                continue;
            }
            void* cached = nullptr;
            if (h->vtable->get_field_ptr(
                    h, static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(ptrs[i])),
                    "m_CachedPtr", &cached) == PROSCENIA_SCRIPT_OK &&
                cached) {
                r->renderer_materials.push_back(self->find_native_mut(cached));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_get_material_array = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->create_object_array || !h->vtable->resolve_handle ||
            argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR || !out_res) {
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_OBJECT;
                out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        std::vector<proscenia_vm_object_t> items;
        if (const auto* r = self->find_native(argv[0].as.ptr)) {
            for (const auto* mat : r->renderer_materials) {
                proscenia_vm_object_t mo = PROSCENIA_VM_HANDLE_NULL;
                if (mat && mat->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                    (void)h->vtable->resolve_handle(h, mat->gc_handle, &mo);
                }
                items.push_back(mo);
            }
        }
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        (void)h->vtable->create_object_array(h, self->cls_material_,
                                             items.empty() ? nullptr : items.data(), items.size(),
                                             &arr, out_err);
        out_res->kind = PROSCENIA_VAL_OBJECT;
        out_res->as.obj = arr;
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_set_mpb = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2 || argv[0].kind != PROSCENIA_VAL_PTR) return PROSCENIA_SCRIPT_OK;
        const auto* r = self->find_native(argv[0].as.ptr);
        if (!r) return PROSCENIA_SCRIPT_OK;
        if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            self->renderer_mpbs_[r] = *static_cast<const NativePropBlock*>(argv[1].as.ptr);
        } else {
            self->renderer_mpbs_.erase(r);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_get_mpb = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2 || argv[0].kind != PROSCENIA_VAL_PTR ||
            argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* r = self->find_native(argv[0].as.ptr);
        auto* dst = static_cast<NativePropBlock*>(argv[1].as.ptr);
        if (r) {
            if (auto it = self->renderer_mpbs_.find(r); it != self->renderer_mpbs_.end()) {
                *dst = it->second;
                return PROSCENIA_SCRIPT_OK;
            }
        }
        dst->floats.clear();
        dst->ints.clear();
        dst->colors.clear();
        dst->textures.clear();
        return PROSCENIA_SCRIPT_OK;
    };

    auto shader_zero_f32 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = 0.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto cam_zero_i64 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                           proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I64;
            out_res->as.i64 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto obj_instantiate_async = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR) {
            return PROSCENIA_SCRIPT_OK;
        }
        // Record the instantiated prefab reference so AsyncInstantiateOperation completion
        // helpers can return the materialized object synchronously.
        NativeAssetObject* orig = self->find_native_mut(argv[0].as.ptr);
        if (orig) {
            mark_hierarchy_prefab(orig, false);
            // async_op_is_done reports completion synchronously on the same frame, so
            // Awake/OnEnable must fire before returning; otherwise callers running immediately
            // after awaiting InstantiateAsync (e.g. ShowUI) get clobbered by next-frame Awake.
            self->awaken_hierarchy_immediate(h, orig);
        }
        const auto op_cls = self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine",
                                                "AsyncInstantiateOperation");
        if (op_cls == PROSCENIA_VM_HANDLE_NULL || !h->vtable->create_object) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_object_t op_obj = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object(h, op_cls, &op_obj, out_err) != PROSCENIA_SCRIPT_OK ||
            op_obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        NativeAssetObject* op_nat = self->attach_native(h, op_obj, 0, "AsyncInstantiateOperation");
        op_nat->owner_go = const_cast<NativeAssetObject*>(orig);
        if (orig && orig->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->resolve_handle &&
            h->vtable->set_field_object) {
            proscenia_vm_object_t orig_obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, orig->gc_handle, &orig_obj) == PROSCENIA_SCRIPT_OK &&
                orig_obj != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_class_t elem_cls =
                    self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Object");
                if (h->vtable->get_object_class) {
                    proscenia_vm_class_t actual_cls = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->get_object_class(h, orig_obj, &actual_cls) == PROSCENIA_SCRIPT_OK &&
                        actual_cls != PROSCENIA_VM_HANDLE_NULL) {
                        elem_cls = actual_cls;
                    }
                }
                if (h->vtable->create_object_array) {
                    proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->create_object_array(h, elem_cls, &orig_obj, 1u, &arr, out_err) ==
                            PROSCENIA_SCRIPT_OK &&
                        arr != PROSCENIA_VM_HANDLE_NULL) {
                        (void)h->vtable->set_field_object(h, op_obj, "m_Result", arr);
                    }
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = op_nat;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto mesh_internal_create = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t*,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_OBJECT &&
            argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL) {
            (void)self->attach_native(h, argv[0].as.obj, 43, "Mesh");
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto resources_find_shader = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                    const proscenia_value_t*, proscenia_value_t* out_res,
                                    proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->create_object || !h->vtable->get_gc_handle_intptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (self->builtin_shader_gc_ == PROSCENIA_VM_HANDLE_NULL) {
            const auto cls_sh =
                self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Shader");
            if (cls_sh != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_object(h, cls_sh, &obj, out_err) == PROSCENIA_SCRIPT_OK &&
                    obj != PROSCENIA_VM_HANDLE_NULL) {
                    NativeAssetObject* sh = self->attach_native(h, obj, 48, "FallbackShader");
                    self->builtin_shader_gc_ = sh->gc_handle;
                }
            }
        }
        if (self->builtin_shader_gc_ != PROSCENIA_VM_HANDLE_NULL && out_res) {
            void* ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, self->builtin_shader_gc_, &ptr) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto anim_curve_create = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = new NativeAnimCurve();
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_destroy = [](void*, proscenia_script_host_t*, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            delete static_cast<NativeAnimCurve*>(argv[0].as.ptr);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_add_key_fv = [](void*, proscenia_script_host_t*, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t idx = -1;
        if (argc >= 3 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* c = static_cast<NativeAnimCurve*>(argv[0].as.ptr);
            NativeAnimCurve::Key k{};
            k.time = argv[1].as.f32;
            k.value = argv[2].as.f32;
            auto it = std::lower_bound(
                c->keys.begin(), c->keys.end(), k.time,
                [](const NativeAnimCurve::Key& a, float t) { return a.time < t; });
            idx = static_cast<int32_t>(it - c->keys.begin());
            c->keys.insert(it, k);
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = idx;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_add_key_kf = [](void*, proscenia_script_host_t*, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t idx = -1;
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
            argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            auto* c = static_cast<NativeAnimCurve*>(argv[0].as.ptr);
            NativeAnimCurve::Key k{};
            std::memcpy(&k, argv[1].as.ptr, sizeof(NativeAnimCurve::Key));
            auto it = std::lower_bound(
                c->keys.begin(), c->keys.end(), k.time,
                [](const NativeAnimCurve::Key& a, float t) { return a.time < t; });
            idx = static_cast<int32_t>(it - c->keys.begin());
            c->keys.insert(it, k);
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = idx;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_len = [](void*, proscenia_script_host_t*, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t len = 0;
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            len = static_cast<int32_t>(static_cast<NativeAnimCurve*>(argv[0].as.ptr)->keys.size());
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = len;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_get_key = [](void*, proscenia_script_host_t*, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
            argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            const auto* c = static_cast<const NativeAnimCurve*>(argv[0].as.ptr);
            const int32_t idx = argv[1].as.i32;
            if (idx >= 0 && static_cast<size_t>(idx) < c->keys.size()) {
                std::memcpy(argv[2].as.ptr, &c->keys[static_cast<size_t>(idx)],
                            sizeof(NativeAnimCurve::Key));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_move_key = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t new_idx = -1;
        if (argc >= 3 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
            argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            auto* c = static_cast<NativeAnimCurve*>(argv[0].as.ptr);
            const int32_t idx = argv[1].as.i32;
            if (idx >= 0 && static_cast<size_t>(idx) < c->keys.size()) {
                c->keys.erase(c->keys.begin() + idx);
            }
            NativeAnimCurve::Key k{};
            std::memcpy(&k, argv[2].as.ptr, sizeof(NativeAnimCurve::Key));
            auto it = std::lower_bound(
                c->keys.begin(), c->keys.end(), k.time,
                [](const NativeAnimCurve::Key& a, float t) { return a.time < t; });
            new_idx = static_cast<int32_t>(it - c->keys.begin());
            c->keys.insert(it, k);
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = new_idx;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_remove_key = [](void*, proscenia_script_host_t*, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* c = static_cast<NativeAnimCurve*>(argv[0].as.ptr);
            const int32_t idx = argv[1].as.i32;
            if (idx >= 0 && static_cast<size_t>(idx) < c->keys.size()) {
                c->keys.erase(c->keys.begin() + idx);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_clear_keys = [](void*, proscenia_script_host_t*, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            static_cast<NativeAnimCurve*>(argv[0].as.ptr)->keys.clear();
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_get_keys = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
            argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            auto* c = static_cast<NativeAnimCurve*>(argv[0].as.ptr);
            auto* wrap = static_cast<BlittableArrayWrapper*>(argv[1].as.ptr);
            wrap->data = c->keys.empty() ? nullptr : c->keys.data();
            wrap->size = static_cast<int32_t>(c->keys.size());
            wrap->update_flags = c->keys.empty() ? 0 : 1; // SizeChanged -> allocate and copy managed Keyframe[]
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_set_keys_span = [](void*, proscenia_script_host_t*, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t*,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
            argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            auto* c = static_cast<NativeAnimCurve*>(argv[0].as.ptr);
            const auto* span = static_cast<const ManagedSpanWrapper*>(argv[1].as.ptr);
            c->keys.clear();
            if (span->begin && span->length > 0 && span->length <= 100000) {
                c->keys.resize(static_cast<size_t>(span->length));
                std::memcpy(c->keys.data(), span->begin,
                            static_cast<size_t>(span->length) * sizeof(NativeAnimCurve::Key));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_get_pre_wrap = [](void*, proscenia_script_host_t*, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr)
                                  ? static_cast<const NativeAnimCurve*>(argv[0].as.ptr)->pre_wrap
                                  : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_set_pre_wrap = [](void*, proscenia_script_host_t*, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            static_cast<NativeAnimCurve*>(argv[0].as.ptr)->pre_wrap = argv[1].as.i32;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_get_post_wrap = [](void*, proscenia_script_host_t*, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr)
                                  ? static_cast<const NativeAnimCurve*>(argv[0].as.ptr)->post_wrap
                                  : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_set_post_wrap = [](void*, proscenia_script_host_t*, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t*,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            static_cast<NativeAnimCurve*>(argv[0].as.ptr)->post_wrap = argv[1].as.i32;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_eval = [](void*, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        float val = (argc >= 2) ? argv[1].as.f32 : 0.0f;
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            val = eval_anim_curve(*static_cast<const NativeAnimCurve*>(argv[0].as.ptr),
                                  argv[1].as.f32);
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = val;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto resources_load_async_inj = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                       const proscenia_value_t*, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        // Unity's managed Resources.LoadAsync stores m_Path/m_Type on the ResourceRequest and
        // delegates GetResult() to Resources.Load(m_Path, m_Type). Return a live AsyncOperation
        // native token so AsyncOperation.InternalSetManagedObject wires completion properly.
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h) return PROSCENIA_SCRIPT_OK;
        NativeAssetObject* op_nat = self->attach_native(h, PROSCENIA_VM_HANDLE_NULL, 0, "ResourceRequest");
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = op_nat;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto async_op_is_done = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                               proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto resources_find_all = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || !h->vtable->create_object_array) {
            return PROSCENIA_SCRIPT_OK;
        }
        const proscenia_vm_object_t req_type =
            (argc >= 1 && argv[0].kind == PROSCENIA_VAL_OBJECT) ? argv[0].as.obj
                                                             : PROSCENIA_VM_HANDLE_NULL;
        std::vector<proscenia_vm_object_t> matches;
        if (h->vtable->resolve_handle) {
            for (const auto& nat : self->objects_) {
                if (!nat || nat->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, nat->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
                    obj == PROSCENIA_VM_HANDLE_NULL) {
                    continue;
                }
                if (req_type != PROSCENIA_VM_HANDLE_NULL && h->vtable->is_instance_of_type) {
                    int32_t ok = 0;
                    if (h->vtable->is_instance_of_type(h, obj, req_type, &ok) != PROSCENIA_SCRIPT_OK ||
                        !ok) {
                        continue;
                    }
                }
                matches.push_back(obj);
            }
        }
        const auto cls_uobj =
            self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Object");
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object_array(h, cls_uobj, matches.data(), matches.size(), &arr,
                                           out_err) == PROSCENIA_SCRIPT_OK &&
            out_res) {
            out_res->as.obj = arr;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto input_zero_f64 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                             proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F64;
            out_res->as.f64 = 0.0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto input_poll_freq = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = 60.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto input_alloc_id = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                             proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = self ? self->next_instance_id_++ : 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto input_ioctl = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                          proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I64;
            out_res->as.i64 = -1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto input_f32_one = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                            proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = 1.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto unsafe_malloc = [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
                            proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (argc < 2) return PROSCENIA_SCRIPT_OK;
        const int64_t size = (argv[0].kind == PROSCENIA_VAL_I64) ? argv[0].as.i64
                             : (argv[0].kind == PROSCENIA_VAL_I32) ? argv[0].as.i32
                                                                : 0;
        if (size <= 0) return PROSCENIA_SCRIPT_OK;
        size_t align = static_cast<size_t>((argv[1].kind == PROSCENIA_VAL_I32 && argv[1].as.i32 > 0)
                                               ? argv[1].as.i32
                                               : 16);
        if (align < sizeof(void*)) align = sizeof(void*);
        // Round up to next power of two for posix_memalign.
        size_t p2 = sizeof(void*);
        while (p2 < align && p2 < 4096u) p2 <<= 1u;
        void* ptr = nullptr;
        if (posix_memalign(&ptr, p2, static_cast<size_t>(size)) == 0 && ptr) {
            std::memset(ptr, 0, static_cast<size_t>(size));
            if (out_res) out_res->as.ptr = ptr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto unsafe_free = [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
                          proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            std::free(argv[0].as.ptr);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto unsafe_memclear = [](void*, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr && argv[1].as.i64 > 0) {
            std::memset(argv[0].as.ptr, 0, static_cast<size_t>(argv[1].as.i64));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto unsafe_memcpy = [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
                            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
            argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr && argv[2].as.i64 > 0) {
            std::memcpy(argv[0].as.ptr, argv[1].as.ptr, static_cast<size_t>(argv[2].as.i64));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto unsafe_memset = [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
                            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr && argv[2].as.i64 > 0) {
            std::memset(argv[0].as.ptr, static_cast<int>(argv[1].as.u32 & 0xFFu),
                        static_cast<size_t>(argv[2].as.i64));
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto async_op_set_managed = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t*,
                                   proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 || argv[0].kind != PROSCENIA_VAL_PTR ||
            argv[1].kind != PROSCENIA_VAL_OBJECT || argv[1].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        NativeAssetObject* op_nat = self->find_native_mut(argv[0].as.ptr);
        const proscenia_vm_object_t op_obj = argv[1].as.obj;
        if (op_nat && op_nat->owner_go && op_nat->owner_go->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
            h->vtable->resolve_handle && h->vtable->create_object_array &&
            h->vtable->set_field_object) {
            proscenia_vm_object_t orig_obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, op_nat->owner_go->gc_handle, &orig_obj) ==
                    PROSCENIA_SCRIPT_OK &&
                orig_obj != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_class_t elem_cls =
                    self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Object");
                if (h->vtable->get_object_class) {
                    proscenia_vm_class_t actual_cls = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->get_object_class(h, orig_obj, &actual_cls) == PROSCENIA_SCRIPT_OK &&
                        actual_cls != PROSCENIA_VM_HANDLE_NULL) {
                        elem_cls = actual_cls;
                    }
                }
                proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_object_array(h, elem_cls, &orig_obj, 1u, &arr, out_err) ==
                        PROSCENIA_SCRIPT_OK &&
                    arr != PROSCENIA_VM_HANDLE_NULL) {
                    (void)h->vtable->set_field_object(h, op_obj, "m_Result", arr);
                }
            }
        }
        proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->retain_handle &&
            h->vtable->retain_handle(h, op_obj, 0, &gh) == PROSCENIA_SCRIPT_OK &&
            gh != PROSCENIA_VM_HANDLE_NULL) {
            self->pending_async_ops_.push_back({op_nat, gh});
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto cam_set_f32 = [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
                          proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        (void)ud; (void)argc; (void)argv;
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_depth = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->cam_depth = argv[1].as.f32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_depth = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = n ? n->cam_depth : 0.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_ortho = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->cam_ortho = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_ortho = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (n && n->cam_ortho) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_ortho_sz = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->cam_ortho_size = argv[1].as.f32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_ortho_sz = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = n ? n->cam_ortho_size : 5.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_fov = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->cam_fov = argv[1].as.f32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_fov = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = n ? n->cam_fov : 60.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_near = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->cam_near = argv[1].as.f32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_far = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->cam_far = argv[1].as.f32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_culling = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->cam_culling_mask = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_culling = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = n ? n->cam_culling_mask : -1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_clear = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->cam_clear_flags = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_clear = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = n ? n->cam_clear_flags : 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_bg = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                std::memcpy(&n->cam_bg_color, argv[1].as.ptr, sizeof(Color));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_bg = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            const Color c = n ? n->cam_bg_color : Color{0.192f, 0.302f, 0.475f, 0.0f};
            std::memcpy(argv[1].as.ptr, &c, sizeof(Color));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto beh_set_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->enabled = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto beh_is_active_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool ok = false;
        if (self && h && argc >= 1) {
            void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
            }
            if (const auto* n = self->find_native(cached)) {
                ok = n->enabled && (!n->owner_go || is_go_hierarchy_active(n->owner_go));
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = ok ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto read_arg_utf8 = [](const proscenia_value_t& v) -> std::string {
        if (v.kind == PROSCENIA_VAL_UTF8_VIEW && v.as.utf8.data) {
            return std::string(v.as.utf8.data, v.as.utf8.length);
        }
        if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) {
            const auto* span = static_cast<const ManagedSpanWrapper*>(v.as.ptr);
            if (span->begin && span->length > 0) {
                std::string out;
                out.reserve(static_cast<size_t>(span->length));
                const auto* u16 = static_cast<const char16_t*>(span->begin);
                for (int32_t i = 0; i < span->length; ++i) {
                    append_codepoint_utf8(out, static_cast<uint32_t>(u16[i]));
                }
                return out;
            }
        }
        return {};
    };
    auto prefs_has_key = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool found = false;
        if (self && argc >= 1) {
            std::string key;
            if (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
                key.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
            } else if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
                if (span->begin && span->length > 0) {
                    const auto* u16 = static_cast<const char16_t*>(span->begin);
                    for (int32_t i = 0; i < span->length; ++i) {
                        append_codepoint_utf8(key, static_cast<uint32_t>(u16[i]));
                    }
                }
            }
            if (!key.empty()) {
                found = self->prefs_int_.contains(key) || self->prefs_float_.contains(key) ||
                        self->prefs_str_.contains(key);
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = found ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    (void)read_arg_utf8;
    auto prefs_set_int = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            std::string key;
            if (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
                key.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
            } else if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
                if (span->begin && span->length > 0) {
                    const auto* u16 = static_cast<const char16_t*>(span->begin);
                    for (int32_t i = 0; i < span->length; ++i) {
                        append_codepoint_utf8(key, static_cast<uint32_t>(u16[i]));
                    }
                }
            }
            if (!key.empty()) self->prefs_int_[key] = argv[1].as.i32;
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = 1; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto prefs_get_int = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = (argc >= 2) ? argv[1].as.i32 : 0;
        if (self && argc >= 1) {
            std::string key;
            if (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
                key.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
            } else if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
                if (span->begin && span->length > 0) {
                    const auto* u16 = static_cast<const char16_t*>(span->begin);
                    for (int32_t i = 0; i < span->length; ++i) {
                        append_codepoint_utf8(key, static_cast<uint32_t>(u16[i]));
                    }
                }
            }
            if (auto it = self->prefs_int_.find(key); it != self->prefs_int_.end()) {
                val = it->second;
            }
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = val; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto prefs_set_float = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            std::string key;
            if (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
                key.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
            } else if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
                if (span->begin && span->length > 0) {
                    const auto* u16 = static_cast<const char16_t*>(span->begin);
                    for (int32_t i = 0; i < span->length; ++i) {
                        append_codepoint_utf8(key, static_cast<uint32_t>(u16[i]));
                    }
                }
            }
            if (!key.empty()) self->prefs_float_[key] = argv[1].as.f32;
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = 1; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto prefs_get_float = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = (argc >= 2) ? argv[1].as.f32 : 0.0f;
        if (self && argc >= 1) {
            std::string key;
            if (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
                key.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
            } else if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
                if (span->begin && span->length > 0) {
                    const auto* u16 = static_cast<const char16_t*>(span->begin);
                    for (int32_t i = 0; i < span->length; ++i) {
                        append_codepoint_utf8(key, static_cast<uint32_t>(u16[i]));
                    }
                }
            }
            if (auto it = self->prefs_float_.find(key); it != self->prefs_float_.end()) {
                val = it->second;
            }
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = val; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto prefs_delete_all = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                               proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self) {
            self->prefs_int_.clear();
            self->prefs_float_.clear();
            self->prefs_str_.clear();
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_get_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Color col{1.0f, 1.0f, 1.0f, 1.0f};
        if (self && argc >= 1) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                col = nat->cr_color;
            }
        }
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &col, sizeof(col));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC4;
            out_res->as.v4 = {col.r, col.g, col.b, col.a};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_set_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            Color col{};
            bool ok = false;
            if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                std::memcpy(&col, argv[1].as.ptr, sizeof(Color));
                ok = true;
            } else if (argv[1].kind == PROSCENIA_VAL_VEC4) {
                col = Color{argv[1].as.v4.x, argv[1].as.v4.y, argv[1].as.v4.z, argv[1].as.v4.w};
                ok = true;
            }
            if (ok) {
                if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                    nat->cr_color = col;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_set_alpha = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (argv[1].kind == PROSCENIA_VAL_F32) {
                    nat->cr_alpha = std::clamp(argv[1].as.f32, 0.0f, 1.0f);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_get_alpha = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        float a = 1.0f;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                a = nat->cr_alpha;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = a;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_set_cull = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                nat->cr_cull = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_get_cull = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        uint8_t c = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                c = nat->cr_cull ? 1u : 0u;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = c;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_set_cull_transparent_mesh = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                           const proscenia_value_t* argv, proscenia_value_t*,
                                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 2) {
            void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
            }
            if (auto* nat = self->find_native_mut(cached)) {
                nat->cr_cull_transparent_mesh = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_get_cull_transparent_mesh = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        uint8_t c = 1;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1) {
            void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
            }
            if (const auto* nat = self->find_native(cached)) {
                c = nat->cr_cull_transparent_mesh ? 1u : 0u;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = c;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto obj_find_objects = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_OBJECT ||
            argv[0].as.obj == PROSCENIA_VM_HANDLE_NULL || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        const proscenia_vm_object_t req_type = argv[0].as.obj;
        const bool include_inactive = (argc >= 2 && argv[1].as.i32 == 1);
        std::vector<proscenia_vm_object_t> matches;
        for (const auto& up : self->objects_) {
            const auto* nat = up.get();
            if (!nat || nat->is_prefab_template || nat->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            if (!include_inactive && nat->owner_go && !is_go_hierarchy_active(nat->owner_go)) {
                continue;
            }
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, nat->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
                obj == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            if (h->vtable->is_instance_of_type) {
                int32_t ok = 0;
                if (h->vtable->is_instance_of_type(h, obj, req_type, &ok) != PROSCENIA_SCRIPT_OK ||
                    !ok) {
                    continue;
                }
            }
            matches.push_back(obj);
        }
        if (out_res && h->vtable->create_object_array_from_type) {
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object_array_from_type(h, req_type, matches.data(),
                                                         matches.size(), &arr,
                                                         out_err) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = arr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto beh_get_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (!n || n->enabled) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_set_layer = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR) {
            if (auto* n = self->find_native_mut(argv[0].as.ptr)) {
                n->layer = static_cast<uint32_t>(argv[1].as.i32);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_get_layer = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* n = (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR)
                                ? self->find_native(argv[0].as.ptr)
                                : nullptr;
            out_res->as.i32 = n ? static_cast<int32_t>(n->layer) : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_null_ptr = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_one_f32 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                             proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = 1.0f; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_display_size = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const float sz[2]{static_cast<float>(self ? self->screen_width_ : 1280),
                              static_cast<float>(self ? self->screen_height_ : 720)};
            std::memcpy(argv[1].as.ptr, sz, sizeof(sz));
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto canvas_default_mat = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                 const proscenia_value_t*, proscenia_value_t* out_res,
                                 proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && h->vtable->create_object && out_res) {
            const auto cls_mat =
                self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Material");
            if (cls_mat != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_object(h, cls_mat, &obj, out_err) == PROSCENIA_SCRIPT_OK &&
                    obj != PROSCENIA_VM_HANDLE_NULL) {
                    (void)self->attach_native(h, obj, 21, "DefaultCanvasMaterial");
                    out_res->as.obj = obj;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_w = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = self ? self->screen_width_ : 1280;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_h = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = self ? self->screen_height_ : 720;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_dpi = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                         proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = 96.0f; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_zero_i32 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                           proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = 0; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_aspect = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                         proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const float w = static_cast<float>(self ? self->screen_width_ : 1280);
        const float h = static_cast<float>(self && self->screen_height_ > 0 ? self->screen_height_
                                                                            : 720);
        if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = w / h; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_rect = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            const Rect r = n ? n->cam_rect : Rect{0.0f, 0.0f, 1.0f, 1.0f};
            std::memcpy(argv[1].as.ptr, &r, sizeof(Rect));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_rect = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                std::memcpy(&n->cam_rect, argv[1].as.ptr, sizeof(Rect));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_pixel_rect = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const float sw = static_cast<float>((self && self->screen_width_ > 0) ? self->screen_width_ : 1280);
        const float sh = static_cast<float>((self && self->screen_height_ > 0) ? self->screen_height_ : 720);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const Rect r = n ? n->cam_rect : Rect{0.0f, 0.0f, 1.0f, 1.0f};
        const Rect pr{r.x * sw, r.y * sh, r.width * sw, r.height * sh};
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &pr, sizeof(Rect));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC4;
            out_res->as.v4 = {pr.x, pr.y, pr.width, pr.height};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_pixel_w = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const float sw = static_cast<float>((self && self->screen_width_ > 0) ? self->screen_width_ : 1280);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const Rect r = n ? n->cam_rect : Rect{0.0f, 0.0f, 1.0f, 1.0f};
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = static_cast<int32_t>(std::lround(r.width * sw));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_pixel_h = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const float sh = static_cast<float>((self && self->screen_height_ > 0) ? self->screen_height_ : 720);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const Rect r = n ? n->cam_rect : Rect{0.0f, 0.0f, 1.0f, 1.0f};
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = static_cast<int32_t>(std::lround(r.height * sh));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_screen_point_to_ray = [](void*, proscenia_script_host_t*, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        Vec2 p{};
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(&p, argv[1].as.ptr, sizeof(Vec2));
        }
        const float ray[6]{p.x, p.y, 0.0f, 0.0f, 0.0f, 1.0f};
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memcpy(argv[3].as.ptr, ray, sizeof(ray));
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, ray, sizeof(ray));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_screen_to_viewport = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const float sw = static_cast<float>((self && self->screen_width_ > 0) ? self->screen_width_ : 1280);
        const float sh = static_cast<float>((self && self->screen_height_ > 0) ? self->screen_height_ : 720);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const Rect r = n ? n->cam_rect : Rect{0.0f, 0.0f, 1.0f, 1.0f};
        Vec3 p = Vec3::zero();
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(&p, argv[1].as.ptr, sizeof(Vec3));
        } else if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_VEC3) {
            p = Vec3{argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
        }
        const float rw = (r.width > 1e-6f) ? r.width : 1.0f;
        const float rh = (r.height > 1e-6f) ? r.height : 1.0f;
        const Vec3 v{(p.x / sw - r.x) / rw, (p.y / sh - r.y) / rh, p.z};
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memcpy(argv[3].as.ptr, &v, sizeof(Vec3));
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, &v, sizeof(Vec3));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC3;
            out_res->as.v3 = {v.x, v.y, v.z};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_viewport_to_screen = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const float sw = static_cast<float>((self && self->screen_width_ > 0) ? self->screen_width_ : 1280);
        const float sh = static_cast<float>((self && self->screen_height_ > 0) ? self->screen_height_ : 720);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const Rect r = n ? n->cam_rect : Rect{0.0f, 0.0f, 1.0f, 1.0f};
        Vec3 p = Vec3::zero();
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(&p, argv[1].as.ptr, sizeof(Vec3));
        } else if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_VEC3) {
            p = Vec3{argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
        }
        const Vec3 v{(r.x + p.x * r.width) * sw, (r.y + p.y * r.height) * sh, p.z};
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memcpy(argv[3].as.ptr, &v, sizeof(Vec3));
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, &v, sizeof(Vec3));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC3;
            out_res->as.v3 = {v.x, v.y, v.z};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_world_to_viewport = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const float sw = static_cast<float>((self && self->screen_width_ > 0) ? self->screen_width_ : 1280);
        const float sh = static_cast<float>((self && self->screen_height_ > 0) ? self->screen_height_ : 720);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const Rect r = n ? n->cam_rect : Rect{0.0f, 0.0f, 1.0f, 1.0f};
        Vec3 p = Vec3::zero();
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(&p, argv[1].as.ptr, sizeof(Vec3));
        } else if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_VEC3) {
            p = Vec3{argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
        }
        Vec3 cw = Vec3::zero();
        if (n && n->owner_go && n->owner_go->transform) {
            const auto* tr = n->owner_go->transform;
            int g = 0;
            while (tr && g++ < 32) {
                cw.x = cw.x * tr->local_scale.x + tr->local_position.x;
                cw.y = cw.y * tr->local_scale.y + tr->local_position.y;
                cw.z += tr->local_position.z;
                tr = tr->parent;
            }
        }
        const float half_h = (n && n->cam_ortho_size > 0.01f) ? n->cam_ortho_size : 5.0f;
        const float aspect = (r.height * sh > 1e-4f) ? ((r.width * sw) / (r.height * sh)) : (sw / sh);
        const float half_w = std::max(0.01f, half_h * aspect);
        const Vec3 v{0.5f + (p.x - cw.x) / (2.0f * half_w),
                     0.5f + (p.y - cw.y) / (2.0f * half_h), p.z - cw.z};
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memcpy(argv[3].as.ptr, &v, sizeof(Vec3));
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, &v, sizeof(Vec3));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC3;
            out_res->as.v3 = {v.x, v.y, v.z};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_world_to_screen = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const float sw = static_cast<float>((self && self->screen_width_ > 0) ? self->screen_width_ : 1280);
        const float sh = static_cast<float>((self && self->screen_height_ > 0) ? self->screen_height_ : 720);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const Rect r = n ? n->cam_rect : Rect{0.0f, 0.0f, 1.0f, 1.0f};
        Vec3 p = Vec3::zero();
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(&p, argv[1].as.ptr, sizeof(Vec3));
        } else if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_VEC3) {
            p = Vec3{argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
        }
        Vec3 cw = Vec3::zero();
        if (n && n->owner_go && n->owner_go->transform) {
            const auto* tr = n->owner_go->transform;
            int g = 0;
            while (tr && g++ < 32) {
                cw.x = cw.x * tr->local_scale.x + tr->local_position.x;
                cw.y = cw.y * tr->local_scale.y + tr->local_position.y;
                cw.z += tr->local_position.z;
                tr = tr->parent;
            }
        }
        const float half_h = (n && n->cam_ortho_size > 0.01f) ? n->cam_ortho_size : 5.0f;
        const float aspect = (r.height * sh > 1e-4f) ? ((r.width * sw) / (r.height * sh)) : (sw / sh);
        const float half_w = std::max(0.01f, half_h * aspect);
        const float vx = 0.5f + (p.x - cw.x) / (2.0f * half_w);
        const float vy = 0.5f + (p.y - cw.y) / (2.0f * half_h);
        const Vec3 v{(r.x + vx * r.width) * sw, (r.y + vy * r.height) * sh, p.z - cw.z};
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memcpy(argv[3].as.ptr, &v, sizeof(Vec3));
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, &v, sizeof(Vec3));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC3;
            out_res->as.v3 = {v.x, v.y, v.z};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_viewport_to_world = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const float sw = static_cast<float>((self && self->screen_width_ > 0) ? self->screen_width_ : 1280);
        const float sh = static_cast<float>((self && self->screen_height_ > 0) ? self->screen_height_ : 720);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const Rect r = n ? n->cam_rect : Rect{0.0f, 0.0f, 1.0f, 1.0f};
        Vec3 p = Vec3::zero();
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(&p, argv[1].as.ptr, sizeof(Vec3));
        } else if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_VEC3) {
            p = Vec3{argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
        }
        Vec3 cw = Vec3::zero();
        if (n && n->owner_go && n->owner_go->transform) {
            const auto* tr = n->owner_go->transform;
            int g = 0;
            while (tr && g++ < 32) {
                cw.x = cw.x * tr->local_scale.x + tr->local_position.x;
                cw.y = cw.y * tr->local_scale.y + tr->local_position.y;
                cw.z += tr->local_position.z;
                tr = tr->parent;
            }
        }
        const float half_h = (n && n->cam_ortho_size > 0.01f) ? n->cam_ortho_size : 5.0f;
        const float aspect = (r.height * sh > 1e-4f) ? ((r.width * sw) / (r.height * sh)) : (sw / sh);
        const float half_w = std::max(0.01f, half_h * aspect);
        const Vec3 v{cw.x + (p.x - 0.5f) * (2.0f * half_w),
                     cw.y + (p.y - 0.5f) * (2.0f * half_h), cw.z + p.z};
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memcpy(argv[3].as.ptr, &v, sizeof(Vec3));
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, &v, sizeof(Vec3));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC3;
            out_res->as.v3 = {v.x, v.y, v.z};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_screen_to_world = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const float sw = static_cast<float>((self && self->screen_width_ > 0) ? self->screen_width_ : 1280);
        const float sh = static_cast<float>((self && self->screen_height_ > 0) ? self->screen_height_ : 720);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const Rect r = n ? n->cam_rect : Rect{0.0f, 0.0f, 1.0f, 1.0f};
        Vec3 p = Vec3::zero();
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(&p, argv[1].as.ptr, sizeof(Vec3));
        } else if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_VEC3) {
            p = Vec3{argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
        }
        Vec3 cw = Vec3::zero();
        if (n && n->owner_go && n->owner_go->transform) {
            const auto* tr = n->owner_go->transform;
            int g = 0;
            while (tr && g++ < 32) {
                cw.x = cw.x * tr->local_scale.x + tr->local_position.x;
                cw.y = cw.y * tr->local_scale.y + tr->local_position.y;
                cw.z += tr->local_position.z;
                tr = tr->parent;
            }
        }
        const float rw = (r.width > 1e-6f) ? r.width : 1.0f;
        const float rh = (r.height > 1e-6f) ? r.height : 1.0f;
        const float vx = (p.x / sw - r.x) / rw;
        const float vy = (p.y / sh - r.y) / rh;
        const float half_h = (n && n->cam_ortho_size > 0.01f) ? n->cam_ortho_size : 5.0f;
        const float aspect = (r.height * sh > 1e-4f) ? ((r.width * sw) / (r.height * sh)) : (sw / sh);
        const float half_w = std::max(0.01f, half_h * aspect);
        const Vec3 v{cw.x + (vx - 0.5f) * (2.0f * half_w),
                     cw.y + (vy - 0.5f) * (2.0f * half_h), cw.z + p.z};
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memcpy(argv[3].as.ptr, &v, sizeof(Vec3));
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, &v, sizeof(Vec3));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC3;
            out_res->as.v3 = {v.x, v.y, v.z};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto zero_i64 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res,
                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I64;
            out_res->as.i64 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto physics2d_empty_hits = [](void*, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
                                   proscenia_value_t* out_res,
                                   proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!h || !h->vtable || !h->vtable->load_assembly_file || !h->vtable->find_class ||
            !h->vtable->create_object_array || !out_res) {
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_vm_class_t s_hit2d_cls = PROSCENIA_VM_HANDLE_NULL;
        static proscenia_script_host_t* s_cached_host = nullptr;
        if (s_cached_host != h) {
            s_cached_host = h;
            s_hit2d_cls = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_assembly_t mod = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->load_assembly_file(h, "UnityEngine.Physics2DModule", &mod, out_err) ==
                    PROSCENIA_SCRIPT_OK &&
                mod != PROSCENIA_VM_HANDLE_NULL) {
                (void)h->vtable->find_class(h, mod, "UnityEngine", "RaycastHit2D", &s_hit2d_cls);
            }
        }
        if (s_hit2d_cls != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object_array(h, s_hit2d_cls, nullptr, 0u, &arr, out_err) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = arr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_world_camera_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (self && h && argc >= 1 && out_res && h->vtable->resolve_handle) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            const auto* cam = n ? n->canvas_world_camera : nullptr;
            if (cam && cam->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, cam->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                    out_res->as.obj = obj;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_world_camera = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (self && h && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && out_res) {
            const auto* n = self->find_native(argv[0].as.ptr);
            const auto* cam = n ? n->canvas_world_camera : nullptr;
            if (cam && cam->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr) {
                void* p = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, cam->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                    out_res->as.ptr = p;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_set_world_camera = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR) {
            if (auto* n = self->find_native_mut(argv[0].as.ptr)) {
                n->canvas_world_camera =
                    (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr)
                        ? self->find_native_mut(argv[1].as.ptr)
                        : nullptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_render_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = n ? n->canvas_render_mode : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_set_render_mode = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR) {
            if (auto* n = self->find_native_mut(argv[0].as.ptr)) {
                n->canvas_render_mode = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_mem_mb = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                             proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 16384;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_vram_mb = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 4096;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_max_gfx_buf = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                  proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I64;
            out_res->as.i64 = 268435456LL;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto quat_to_euler_rad = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        // Unity public docs: Euler angles use intrinsic ZXY rotation order (R = Ry * Rx * Rz).
        Quat q{};
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            std::memcpy(&q, argv[0].as.ptr, sizeof(Quat));
        }
        const float len_sq = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
        if (len_sq > 1e-12f) {
            const float inv = 1.0f / std::sqrt(len_sq);
            q.x *= inv;
            q.y *= inv;
            q.z *= inv;
            q.w *= inv;
        } else {
            q = Quat{0.0f, 0.0f, 0.0f, 1.0f};
        }
        const float r00 = 1.0f - 2.0f * (q.y * q.y + q.z * q.z);
        const float r02 = 2.0f * (q.x * q.z + q.w * q.y);
        const float r10 = 2.0f * (q.x * q.y + q.w * q.z);
        const float r11 = 1.0f - 2.0f * (q.x * q.x + q.z * q.z);
        const float r12 = 2.0f * (q.y * q.z - q.w * q.x);
        const float r20 = 2.0f * (q.x * q.z - q.w * q.y);
        const float r22 = 1.0f - 2.0f * (q.x * q.x + q.y * q.y);
        const float sin_x = std::clamp(-r12, -1.0f, 1.0f);
        const float ex = std::asin(sin_x);
        float ey = 0.0f;
        float ez = 0.0f;
        if (std::fabs(sin_x) < 0.999999f) {
            ey = std::atan2(r02, r22);
            ez = std::atan2(r10, r11);
        } else {
            ey = std::atan2(-r20, r00);
            ez = 0.0f;
        }
        const Vec3 euler{ex, ey, ez};
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &euler, sizeof(Vec3));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC3;
            out_res->as.v3 = {euler.x, euler.y, euler.z};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto quat_from_euler_rad = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        Vec3 e = Vec3::zero();
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            std::memcpy(&e, argv[0].as.ptr, sizeof(Vec3));
        }
        const float cx = std::cos(e.x * 0.5f);
        const float sx = std::sin(e.x * 0.5f);
        const float cy = std::cos(e.y * 0.5f);
        const float sy = std::sin(e.y * 0.5f);
        const float cz = std::cos(e.z * 0.5f);
        const float sz = std::sin(e.z * 0.5f);
        const Quat q{
            cy * sx * cz + sy * cx * sz,
            sy * cx * cz - cy * sx * sz,
            cy * cx * sz - sy * sx * cz,
            cy * cx * cz + sy * sx * sz,
        };
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &q, sizeof(Quat));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_QUAT;
            out_res->as.v4 = {q.x, q.y, q.z, q.w};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto input_zero_f32 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                             proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = 0.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_get_components_internal = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                         const proscenia_value_t* argv, proscenia_value_t* out_res,
                                         proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 7) return PROSCENIA_SCRIPT_OK;
        const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
        const auto* go = nat ? (nat->class_id == 1 ? nat : nat->owner_go) : nullptr;
        const proscenia_vm_object_t type_obj =
            (argv[1].kind == PROSCENIA_VAL_OBJECT) ? argv[1].as.obj : PROSCENIA_VM_HANDLE_NULL;
        const bool recursive = (argv[3].kind == PROSCENIA_VAL_BOOL) ? (argv[3].as.b != 0) : false;
        const bool include_inactive = (argv[4].kind == PROSCENIA_VAL_BOOL)
                                          ? (argv[4].as.b != 0)
                                          : (argv[4].as.i32 != 0);
        const bool reverse = (argv[5].kind == PROSCENIA_VAL_BOOL)
                                 ? (argv[5].as.b != 0)
                                 : (argv[5].as.i32 != 0);
        const proscenia_vm_object_t result_list =
            (argv[6].kind == PROSCENIA_VAL_OBJECT) ? argv[6].as.obj : PROSCENIA_VM_HANDLE_NULL;

        auto is_active_in_hierarchy = [](const NativeAssetObject* cur_go) -> bool {
            const NativeAssetObject* cur = cur_go;
            for (int depth = 0; cur && depth < 64; ++depth) {
                if (!cur->active_self) return false;
                if (!cur->transform || !cur->transform->parent) break;
                cur = cur->transform->parent->owner_go;
            }
            return true;
        };

        std::vector<proscenia_vm_object_t> matches;
        auto append_go_comps = [&](const NativeAssetObject* cur_go) {
            if (!cur_go) return;
            for (const auto* comp : cur_go->components) {
                if (!comp || comp->gc_handle == PROSCENIA_VM_HANDLE_NULL || !h->vtable->resolve_handle) {
                    continue;
                }
                proscenia_vm_object_t cobj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, comp->gc_handle, &cobj) != PROSCENIA_SCRIPT_OK ||
                    cobj == PROSCENIA_VM_HANDLE_NULL) {
                    continue;
                }
                int32_t ok = 1;
                if (type_obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->is_instance_of_type) {
                    ok = 0;
                    (void)h->vtable->is_instance_of_type(h, cobj, type_obj, &ok);
                }
                if (ok) matches.push_back(cobj);
            }
        };
        if (reverse) {
            // Public Unity GetComponentsInParent maps to GetComponentsInternal(..., reverse=true).
            const NativeAssetObject* cur_go = go;
            for (int depth = 0; cur_go && depth < 64; ++depth) {
                if (include_inactive || is_active_in_hierarchy(cur_go)) {
                    append_go_comps(cur_go);
                }
                if (!recursive || !cur_go->transform || !cur_go->transform->parent) break;
                cur_go = cur_go->transform->parent->owner_go;
            }
        } else {
            auto collect_go = [&](auto&& self_fn, const NativeAssetObject* cur_go, int depth) -> void {
                if (!cur_go || depth > 32) return;
                if (!include_inactive && !cur_go->active_self) return;
                append_go_comps(cur_go);
                if (recursive && cur_go->transform) {
                    for (const auto* ch_tr : cur_go->transform->children) {
                        if (ch_tr && ch_tr->owner_go) {
                            self_fn(self_fn, ch_tr->owner_go, depth + 1);
                        }
                    }
                }
            };
            if (!recursive || include_inactive || is_active_in_hierarchy(go)) {
                collect_go(collect_go, go, 0);
            }
        }

        if (result_list != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_object_class &&
            h->vtable->find_method && h->vtable->invoke_method) {
            proscenia_vm_class_t lcls = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->get_object_class(h, result_list, &lcls) == PROSCENIA_SCRIPT_OK) {
                proscenia_vm_method_t m_clear = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->find_method(h, lcls, "Clear", 0u, &m_clear) == PROSCENIA_SCRIPT_OK &&
                    m_clear != PROSCENIA_VM_HANDLE_NULL) {
                    (void)h->vtable->invoke_method(h, m_clear, result_list, 0u, nullptr, nullptr,
                                                   nullptr);
                }
                proscenia_vm_method_t m_add = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->find_method(h, lcls, "Add", 1u, &m_add) == PROSCENIA_SCRIPT_OK &&
                    m_add != PROSCENIA_VM_HANDLE_NULL) {
                    for (auto cobj : matches) {
                        proscenia_value_t av{};
                        av.kind = PROSCENIA_VAL_OBJECT;
                        av.as.obj = cobj;
                        (void)h->vtable->invoke_method(h, m_add, result_list, 1u, &av, nullptr,
                                                       nullptr);
                    }
                }
            }
            return PROSCENIA_SCRIPT_OK;
        }
        if (out_res && type_obj != PROSCENIA_VM_HANDLE_NULL &&
            h->vtable->create_object_array_from_type) {
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object_array_from_type(h, type_obj, matches.data(),
                                                         matches.size(), &arr,
                                                         out_err) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = arr;
                return PROSCENIA_SCRIPT_OK;
            }
        }
        if (out_res && h->vtable->create_object_array) {
            proscenia_vm_class_t elem_cls =
                self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Component");
            if (!matches.empty() && h->vtable->get_object_class) {
                proscenia_vm_class_t actual = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->get_object_class(h, matches[0], &actual) == PROSCENIA_SCRIPT_OK &&
                    actual != PROSCENIA_VM_HANDLE_NULL) {
                    elem_cls = actual;
                }
            }
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object_array(h, elem_cls, matches.data(), matches.size(), &arr,
                                               out_err) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = arr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto comp_get_components_list = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t*,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 3 ||
            argv[2].kind != PROSCENIA_VAL_OBJECT || argv[2].as.obj == PROSCENIA_VM_HANDLE_NULL ||
            !h->vtable->get_object_class || !h->vtable->find_method ||
            !h->vtable->invoke_method) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
        const auto* go = nat ? (nat->class_id == 1 ? nat : nat->owner_go) : nullptr;
        const proscenia_vm_object_t list_obj = argv[2].as.obj;
        proscenia_vm_class_t list_cls = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->get_object_class(h, list_obj, &list_cls) != PROSCENIA_SCRIPT_OK) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_method_t m_clear = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->find_method(h, list_cls, "Clear", 0u, &m_clear) == PROSCENIA_SCRIPT_OK &&
            m_clear != PROSCENIA_VM_HANDLE_NULL) {
            (void)h->vtable->invoke_method(h, m_clear, list_obj, 0u, nullptr, nullptr, nullptr);
        }
        if (!go) return PROSCENIA_SCRIPT_OK;
        const proscenia_vm_object_t search_type =
            (argv[1].kind == PROSCENIA_VAL_OBJECT) ? argv[1].as.obj : PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_add = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->find_method(h, list_cls, "Add", 1u, &m_add) != PROSCENIA_SCRIPT_OK ||
            m_add == PROSCENIA_VM_HANDLE_NULL || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        for (const auto* c : go->components) {
            if (!c || c->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
            proscenia_vm_object_t cobj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, c->gc_handle, &cobj) != PROSCENIA_SCRIPT_OK ||
                cobj == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            if (search_type != PROSCENIA_VM_HANDLE_NULL && h->vtable->is_instance_of_type) {
                int32_t ok = 0;
                if (h->vtable->is_instance_of_type(h, cobj, search_type, &ok) != PROSCENIA_SCRIPT_OK ||
                    !ok) {
                    continue;
                }
            }
            proscenia_value_t arg{};
            arg.kind = PROSCENIA_VAL_OBJECT;
            arg.as.obj = cobj;
            (void)h->vtable->invoke_method(h, m_add, list_obj, 1u, &arg, nullptr, nullptr);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct GoHierarchyLookup {
        static proscenia_script_status_t run(void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                                          int mode) {
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_PTR;
                out_res->as.ptr = nullptr;
            }
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (!self || !h || argc < 2 || !h->vtable->resolve_handle ||
                !h->vtable->get_gc_handle_intptr) {
                return PROSCENIA_SCRIPT_OK;
            }
            const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
            const auto* start_go = nat ? (nat->class_id == 1 ? nat : nat->owner_go) : nullptr;
            if (!start_go) return PROSCENIA_SCRIPT_OK;
            const proscenia_vm_object_t req_type =
                (argv[1].kind == PROSCENIA_VAL_OBJECT) ? argv[1].as.obj : PROSCENIA_VM_HANDLE_NULL;
            const bool include_inactive = (argc >= 3 && argv[2].kind == PROSCENIA_VAL_BOOL)
                                              ? (argv[2].as.b != 0)
                                              : false;

            auto match_go = [&](const NativeAssetObject* go) -> const NativeAssetObject* {
                if (!go) return nullptr;
                if (!include_inactive && !go->active_self) return nullptr;
                for (const auto* c : go->components) {
                    if (!c || c->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
                    proscenia_vm_object_t cobj = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->resolve_handle(h, c->gc_handle, &cobj) != PROSCENIA_SCRIPT_OK ||
                        cobj == PROSCENIA_VM_HANDLE_NULL) {
                        continue;
                    }
                    if (req_type != PROSCENIA_VM_HANDLE_NULL && h->vtable->is_instance_of_type) {
                        int32_t ok = 0;
                        if (h->vtable->is_instance_of_type(h, cobj, req_type, &ok) !=
                                PROSCENIA_SCRIPT_OK ||
                            !ok) {
                            continue;
                        }
                    }
                    return c;
                }
                return nullptr;
            };

            const NativeAssetObject* hit = nullptr;
            if (mode == 0) {
                hit = match_go(start_go);
            } else if (mode == 1) { // parent chain
                const NativeAssetObject* cur_tr = start_go->transform;
                for (int depth = 0; depth < 64 && !hit; ++depth) {
                    const NativeAssetObject* cur_go =
                        (depth == 0) ? start_go : (cur_tr ? cur_tr->owner_go : nullptr);
                    if (cur_go) hit = match_go(cur_go);
                    if (!cur_tr || !cur_tr->parent) break;
                    cur_tr = cur_tr->parent;
                }
            } else { // children DFS
                auto dfs = [&](auto&& fn, const NativeAssetObject* go, int depth) -> void {
                    if (!go || depth > 32 || hit) return;
                    hit = match_go(go);
                    if (hit || !go->transform) return;
                    for (const auto* ch_tr : go->transform->children) {
                        if (ch_tr && ch_tr->owner_go) {
                            fn(fn, ch_tr->owner_go, depth + 1);
                            if (hit) return;
                        }
                    }
                };
                dfs(dfs, start_go, 0);
            }

            if (hit && out_res) {
                void* gc_ptr = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, hit->gc_handle, &gc_ptr) ==
                    PROSCENIA_SCRIPT_OK) {
                    out_res->as.ptr = gc_ptr;
                }
            }
            return PROSCENIA_SCRIPT_OK;
        }
    };
    auto go_get_comp_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        return GoHierarchyLookup::run(ud, h, argc, argv, out_res, 0);
    };
    auto go_get_comp_parent_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        return GoHierarchyLookup::run(ud, h, argc, argv, out_res, 1);
    };
    auto go_get_comp_child_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        return GoHierarchyLookup::run(ud, h, argc, argv, out_res, 2);
    };
    auto go_get_comp_fast_path = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc < 3 || argv[2].kind != PROSCENIA_VAL_PTR || !argv[2].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        // Public Unity FastPath convention: argv[2] points one reference-slot past the result.
        auto* result_slot = reinterpret_cast<proscenia_vm_object_t*>(argv[2].as.ptr) - 1;
        *result_slot = PROSCENIA_VM_HANDLE_NULL;
        if (!self || !h || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        void* native_ptr = nullptr;
        if (argv[0].kind == PROSCENIA_VAL_PTR) {
            native_ptr = argv[0].as.ptr;
        } else if (argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL &&
                   h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &native_ptr);
        }
        const auto* nat = self->find_native(native_ptr);
        const auto* go = nat ? (nat->class_id == 1 ? nat : nat->owner_go) : nullptr;
        if (!go) return PROSCENIA_SCRIPT_OK;
        const proscenia_vm_object_t req_type =
            (argv[1].kind == PROSCENIA_VAL_OBJECT) ? argv[1].as.obj : PROSCENIA_VM_HANDLE_NULL;
        for (const auto* c : go->components) {
            if (!c || c->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
            proscenia_vm_object_t cobj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, c->gc_handle, &cobj) != PROSCENIA_SCRIPT_OK ||
                cobj == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            if (req_type != PROSCENIA_VM_HANDLE_NULL && h->vtable->is_instance_of_type) {
                int32_t ok = 0;
                if (h->vtable->is_instance_of_type(h, cobj, req_type, &ok) != PROSCENIA_SCRIPT_OK ||
                    !ok) {
                    continue;
                }
            }
            *result_slot = cobj;
            return PROSCENIA_SCRIPT_OK;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto mixer_find_groups = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                const proscenia_value_t*, proscenia_value_t* out_res,
                                proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || self->cls_audio_mixer_group_ == PROSCENIA_VM_HANDLE_NULL ||
            !h->vtable->create_object || !h->vtable->create_object_array) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_object_t grp = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object(h, self->cls_audio_mixer_group_, &grp, out_err) ==
                PROSCENIA_SCRIPT_OK &&
            grp != PROSCENIA_VM_HANDLE_NULL) {
            (void)self->attach_native(h, grp, 243, "Master");
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object_array(h, self->cls_audio_mixer_group_, &grp, 1u, &arr,
                                               out_err) == PROSCENIA_SCRIPT_OK &&
                out_res) {
                out_res->as.obj = arr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto mat_get_keywords = [](void*, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
                               proscenia_value_t* out_res,
                               proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (h && h->vtable && h->vtable->create_string_array && out_res) {
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_string_array(h, nullptr, 0u, &arr, out_err) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = arr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto cg_set_alpha = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                const float prev = n->canvas_alpha;
                n->canvas_alpha = argv[1].as.f32;
                n->canvas_alpha_touched = true;
                static const bool trace_ui = (std::getenv("PROSCENIA_TRACE_UI") != nullptr);
                if (trace_ui && ((prev <= 0.01f && n->canvas_alpha > 0.01f) ||
                                 (prev > 0.01f && n->canvas_alpha <= 0.01f))) {
                    std::fprintf(stderr, "[TRACE-CG] go=\"%s\" alpha %.2f -> %.2f\n",
                                 n->owner_go ? n->owner_go->name_utf8.c_str() : n->name_utf8.c_str(),
                                 prev, n->canvas_alpha);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cg_get_alpha = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = n ? n->canvas_alpha : 1.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cg_set_interact = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                const bool next = (argv[1].as.b != 0);
                if (n->canvas_interactable != next) {
                    n->canvas_interactable = next;
                    if (n->owner_go && !n->is_prefab_template) {
                        self->notify_canvas_group_changed(h, n->owner_go);
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cg_get_interact = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (!n || n->canvas_interactable) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cg_set_blocks = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->canvas_blocks_raycasts = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cg_get_blocks = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (!n || n->canvas_blocks_raycasts) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_anchor_min = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            *static_cast<Vec2*>(argv[1].as.ptr) = n ? n->anchor_min : Vec2{0.5f, 0.5f};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_anchor_min = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->anchor_min = *static_cast<const Vec2*>(argv[1].as.ptr);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_anchor_max = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            *static_cast<Vec2*>(argv[1].as.ptr) = n ? n->anchor_max : Vec2{0.5f, 0.5f};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_anchor_max = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->anchor_max = *static_cast<const Vec2*>(argv[1].as.ptr);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_anchored_pos = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            *static_cast<Vec2*>(argv[1].as.ptr) = n ? n->anchored_position : Vec2{0.0f, 0.0f};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_anchored_pos = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->anchored_position = *static_cast<const Vec2*>(argv[1].as.ptr);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_size_delta = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            *static_cast<Vec2*>(argv[1].as.ptr) = n ? n->size_delta : Vec2{100.0f, 100.0f};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_size_delta = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->size_delta = *static_cast<const Vec2*>(argv[1].as.ptr);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_pivot = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            *static_cast<Vec2*>(argv[1].as.ptr) = n ? n->pivot : Vec2{0.5f, 0.5f};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_pivot = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->pivot = *static_cast<const Vec2*>(argv[1].as.ptr);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_rect = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            if (n) {
                const Vec2 sz = RectTransformHelper::calc_size(self, n, 0);
                *static_cast<Rect*>(argv[1].as.ptr) =
                    Rect{-sz.x * n->pivot.x, -sz.y * n->pivot.y, sz.x, sz.y};
            } else {
                *static_cast<Rect*>(argv[1].as.ptr) = Rect{0.0f, 0.0f, 0.0f, 0.0f};
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_get_rect = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            *static_cast<Rect*>(argv[1].as.ptr) = n ? n->sprite_rect : Rect{};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_get_border = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            *static_cast<Vec4*>(argv[1].as.ptr) = n ? n->sprite_border : Vec4{};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_get_pivot = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            *static_cast<Vec2*>(argv[1].as.ptr) = n ? n->sprite_pivot : Vec2{0.5f, 0.5f};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_get_texture_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !h->vtable->resolve_handle) return PROSCENIA_SCRIPT_OK;
        const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
        if (n && n->sprite_texture && n->sprite_texture->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
            out_res) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, n->sprite_texture->gc_handle, &obj) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_get_texture = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR ||
            !h->vtable->get_gc_handle_intptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* n = self->find_native(argv[0].as.ptr);
        if (n && n->sprite_texture && n->sprite_texture->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
            out_res) {
            void* gc_ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, n->sprite_texture->gc_handle, &gc_ptr) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = gc_ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_noop = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                      proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_false = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto zero_i32 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto zero_u64 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_U64;
            out_res->as.u64 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto zero_f32 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = 0.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto one_f32 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                      proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = 1.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto zero_f64 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F64;
            out_res->as.f64 = 0.0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto dummy_handle_ptr = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                               proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        static uint8_t kDummyNativeObj[16] = {};
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = kDummyNativeObj;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto null_obj = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto shader_find = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || self->cls_shader_ == PROSCENIA_VM_HANDLE_NULL ||
            !h->vtable->create_object) {
            return PROSCENIA_SCRIPT_OK;
        }
        std::string name = "Shader";
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
            name.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
        }
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object(h, self->cls_shader_, &obj, out_err) == PROSCENIA_SCRIPT_OK &&
            obj != PROSCENIA_VM_HANDLE_NULL) {
            (void)self->attach_native(h, obj, 48, name);
            if (out_res) out_res->as.obj = obj;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_quit_noop = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        log_message(LogLevel::Warning, "Application.Quit requested (ignored in host)");
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_get_target_fps = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                 proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 60;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto display_relative_mouse_at = [](void*, proscenia_script_host_t*, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            const float x = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_I32)
                                ? static_cast<float>(argv[0].as.i32)
                                : 0.0f;
            const float y = (argc >= 2 && argv[1].kind == PROSCENIA_VAL_I32)
                                ? static_cast<float>(argv[1].as.i32)
                                : 0.0f;
            const float v[3]{x, y, 0.0f};
            std::memcpy(argv[3].as.ptr, v, sizeof(v));
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto null_ptr = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ab_load_from_file = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_UTF8_VIEW ||
            !argv[0].as.utf8.data || !h->vtable->create_object) {
            return PROSCENIA_SCRIPT_OK;
        }
        std::string path(argv[0].as.utf8.data, argv[0].as.utf8.length);
        std::replace(path.begin(), path.end(), '\\', '/');
        auto probe_r = AssetBundleHeader::probe_file(path);
        if (!probe_r) {
            log_message(LogLevel::Warning, "[AB] LoadFromFile failed: " + path + " (" +
                                               probe_r.error().message + ")");
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_class_t cls_ab =
            self->resolve_class(h, "UnityEngine.AssetBundleModule", "UnityEngine", "AssetBundle");
        if (cls_ab == PROSCENIA_VM_HANDLE_NULL) {
            cls_ab = self->resolve_class(h, "UnityEngine", "UnityEngine", "AssetBundle");
        }
        if (cls_ab == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_object_t ab_obj = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object(h, cls_ab, &ab_obj, out_err) == PROSCENIA_SCRIPT_OK &&
            ab_obj != PROSCENIA_VM_HANDLE_NULL) {
            (void)self->attach_native(h, ab_obj, 142, path);
            if (out_res) out_res->as.obj = ab_obj;
            log_message(LogLevel::Info, "[AB] LoadFromFile ok: " + path + " (UnityFS v" +
                                            std::to_string(probe_r.value().format_version) + ")");
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ab_load_asset = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 3 || argv[2].kind != PROSCENIA_VAL_OBJECT ||
            argv[2].as.obj == PROSCENIA_VM_HANDLE_NULL || !h->vtable->create_object_from_type) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* ab = self->find_native(extract_native_ptr(h, argv[0]));
        std::string name;
        if (argv[1].kind == PROSCENIA_VAL_UTF8_VIEW && argv[1].as.utf8.data) {
            name.assign(argv[1].as.utf8.data, argv[1].as.utf8.length);
        }
        if (!ab) return PROSCENIA_SCRIPT_OK;
        // Create a lightweight placeholder for VideoClip requests so large UnityFS video bundles
        // (hundreds of MB) don't get buffered into RAM when no video decoder backend is attached.
        proscenia_vm_object_t asset_obj = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object_from_type(h, argv[2].as.obj, &asset_obj, out_err) ==
                PROSCENIA_SCRIPT_OK &&
            asset_obj != PROSCENIA_VM_HANDLE_NULL) {
            int32_t cid = 0;
            proscenia_vm_class_t acls = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_method_t m_fc = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->get_object_class && h->vtable->find_method &&
                h->vtable->get_object_class(h, asset_obj, &acls) == PROSCENIA_SCRIPT_OK && acls &&
                h->vtable->find_method(h, acls, "get_frameCount", 0u, &m_fc) == PROSCENIA_SCRIPT_OK &&
                m_fc != PROSCENIA_VM_HANDLE_NULL) {
                cid = 329; // VideoClip
            }
            if (cid == 329) {
                (void)self->attach_native(h, asset_obj, 329, name.empty() ? ab->name_utf8 : name);
                if (out_res) out_res->as.obj = asset_obj;
                log_message(LogLevel::Info, "[AB] LoadAsset VideoClip \"" + name + "\" from " +
                                                ab->name_utf8);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ab_get_all_names = [](void*, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
                               proscenia_value_t* out_res,
                               proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            if (h && h->vtable->create_string_array) {
                proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_string_array(h, nullptr, 0u, &arr, out_err) ==
                    PROSCENIA_SCRIPT_OK) {
                    out_res->as.obj = arr;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_clip = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            auto* vp = self->find_native_mut(extract_native_ptr(h, argv[0]));
            if (!vp && argv[0].kind == PROSCENIA_VAL_OBJECT &&
                argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL) {
                vp = self->attach_native(h, argv[0].as.obj, 328, "VideoPlayer");
            }
            auto* clip = self->find_native_mut(extract_native_ptr(h, argv[1]));
            if (vp) {
                vp->vp_clip = clip;
                if (vp->vp_clip && !vp->vp_clip->name_utf8.empty()) {
                    vp->vp_prepared = true;
                    vp->vp_playing = true;
                    vp->vp_paused = false;
                    vp->vp_time = 0.0;
                    ++vp->vp_generation;
                    self->pending_video_events_.push_back(
                        {vp, VideoEventKind::PrepareCompleted, vp->vp_generation, 2});
                    log_message(LogLevel::Info, "[VIDEO] Auto-play clip \"" + vp->vp_clip->name_utf8 +
                                                    "\" (no decoder backend; auto-completing)");
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_clip_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !out_res || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* vp = self->find_native(extract_native_ptr(h, argv[0]));
        if (vp && vp->vp_clip && vp->vp_clip->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, vp->vp_clip->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_clip_ptr = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !out_res || !h->vtable->get_gc_handle_intptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* vp = self->find_native(extract_native_ptr(h, argv[0]));
        if (vp && vp->vp_clip && vp->vp_clip->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            void* gc_ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, vp->vp_clip->gc_handle, &gc_ptr) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = gc_ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_length = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                            proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F64;
            out_res->as.f64 = 0.1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_loop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* vp = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                vp->vp_loop = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_loop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (vp && vp->vp_loop) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_prepare = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* vp = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                vp->vp_prepared = true;
                self->pending_video_events_.push_back(
                    {vp, VideoEventKind::PrepareCompleted, vp->vp_generation});
                log_message(LogLevel::Info, "[VIDEO] Prepare \"" + vp->name_utf8 + "\"");
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_play = [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
                      proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* vp = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                vp->vp_prepared = true;
                vp->vp_playing = true;
                vp->vp_paused = false;
                vp->vp_time = 0.0;
                ++vp->vp_generation;
                self->pending_video_events_.push_back(
                    {vp, VideoEventKind::Started, vp->vp_generation});
                log_message(LogLevel::Info, "[VIDEO] Play \"" + vp->name_utf8 +
                                                "\" (no decoder backend; auto-completing)");
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_pause = [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
                       proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* vp = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                vp->vp_playing = false;
                vp->vp_paused = true;
                ++vp->vp_generation;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_stop = [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
                      proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* vp = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                vp->vp_playing = false;
                vp->vp_paused = false;
                ++vp->vp_generation;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_time = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F64;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f64 = vp ? vp->vp_time : 0.0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_playing = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (vp && vp->vp_playing) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_paused = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (vp && vp->vp_paused) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto mat_set_texture = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
        NativeAssetObject* tex = self->find_native_mut(extract_native_ptr(h, argv[2]));
        if (!tex || (tex->class_id != 28 && tex->class_id != 84)) {
            return PROSCENIA_SCRIPT_OK;
        }
        const NativeAssetObject* mat = self->find_native(extract_native_ptr(h, argv[0]));
        const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        if (mat) {
            auto& slots = self->material_textures_[mat];
            bool found = false;
            for (auto& kv : slots) {
                if (kv.first == name_id) {
                    kv.second = tex;
                    found = true;
                    break;
                }
            }
            if (!found) slots.emplace_back(name_id, tex);
        }
        if (self->texture_bound_cb_ && !tex->file_key.empty() && tex->path_id != 0) {
            NativeAssetObject dummy_mat;
            self->texture_bound_cb_(mat ? *mat : dummy_mat, name_id, *tex);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_get_texture_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 || !h->vtable->resolve_handle) return PROSCENIA_SCRIPT_OK;
        const NativeAssetObject* mat = self->find_native(extract_native_ptr(h, argv[0]));
        const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        if (!mat) return PROSCENIA_SCRIPT_OK;
        auto it = self->material_textures_.find(mat);
        if (it == self->material_textures_.end()) return PROSCENIA_SCRIPT_OK;
        for (const auto& kv : it->second) {
            if (kv.first == name_id && kv.second && kv.second->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, kv.second->gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
                    out_res) {
                    out_res->as.obj = obj;
                }
                return PROSCENIA_SCRIPT_OK;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_get_texture = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 || argv[0].kind != PROSCENIA_VAL_PTR || !argv[0].as.ptr ||
            !h->vtable->get_gc_handle_intptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        const NativeAssetObject* mat = self->find_native(argv[0].as.ptr);
        const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        if (!mat) return PROSCENIA_SCRIPT_OK;
        auto it = self->material_textures_.find(mat);
        if (it == self->material_textures_.end()) return PROSCENIA_SCRIPT_OK;
        for (const auto& kv : it->second) {
            if (kv.first == name_id && kv.second && kv.second->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                void* ptr = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, kv.second->gc_handle, &ptr) ==
                        PROSCENIA_SCRIPT_OK &&
                    out_res) {
                    out_res->as.ptr = ptr;
                }
                break;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto audio_set_clip = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!src) return PROSCENIA_SCRIPT_OK;
        void* clip_ptr = extract_native_ptr(h, argv[1]);
        src->bound_clip = clip_ptr ? self->find_native_mut(clip_ptr) : nullptr;
        return PROSCENIA_SCRIPT_OK;
    };
    static auto* s_job_refl_set = new std::unordered_set<uintptr_t>();
    auto jobs_create_refl_data = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        struct NativeJobReflData {
            uint64_t magic;
            proscenia_vm_gc_handle_t exec_delegate_gc;
        };
        auto* rec = new NativeJobReflData{0x554E49544A4F4231ULL, PROSCENIA_VM_HANDLE_NULL};
        s_job_refl_set->insert(reinterpret_cast<uintptr_t>(rec));
        // Unity 6 passes (type, type, jobType, managedJobFunction0, ...);
        // Unity 2018.2 passes (type, jobType, managedJobFunction0, managedJobFunction1, ...).
        if (h && h->vtable->retain_handle) {
            if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_OBJECT &&
                argv[3].as.obj != PROSCENIA_VM_HANDLE_NULL) {
                (void)h->vtable->retain_handle(h, argv[3].as.obj, 0, &rec->exec_delegate_gc);
            } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_OBJECT &&
                       argv[2].as.obj != PROSCENIA_VM_HANDLE_NULL) {
                (void)h->vtable->retain_handle(h, argv[2].as.obj, 0, &rec->exec_delegate_gc);
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = rec;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto jobs_schedule_inj = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        struct NativeJobReflData {
            uint64_t magic;
            proscenia_vm_gc_handle_t exec_delegate_gc;
        };
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memset(argv[1].as.ptr, 0, 16u); // Completed JobHandle.
        }
        if (h && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
            h->vtable->resolve_handle && h->vtable->get_object_class && h->vtable->find_method &&
            h->vtable->invoke_method) {
            const auto* words = static_cast<const uintptr_t*>(argv[0].as.ptr);
            void* job_data_ptr = reinterpret_cast<void*>(words[0]);
            // Unity 2018.2 JobScheduleParameters layout:
            //   [0..1] JobHandle Dependency (16B), [2] ScheduleMode, [3] ReflectionData, [4] JobDataPtr
            // Newer layouts:
            //   [0] JobDataPtr, [1] ReflectionData, ...
            const NativeJobReflData* rec = nullptr;
            if (s_job_refl_set->contains(words[3])) {
                rec = reinterpret_cast<const NativeJobReflData*>(words[3]);
                job_data_ptr = reinterpret_cast<void*>(words[4]);
            } else if (s_job_refl_set->contains(words[1])) {
                rec = reinterpret_cast<const NativeJobReflData*>(words[1]);
                job_data_ptr = reinterpret_cast<void*>(words[0]);
            }
            if (rec && rec->exec_delegate_gc != PROSCENIA_VM_HANDLE_NULL && job_data_ptr) {
                proscenia_vm_object_t del_obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, rec->exec_delegate_gc, &del_obj) ==
                        PROSCENIA_SCRIPT_OK &&
                    del_obj != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_vm_class_t del_cls = PROSCENIA_VM_HANDLE_NULL;
                    proscenia_vm_method_t m_invoke = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->get_object_class(h, del_obj, &del_cls) == PROSCENIA_SCRIPT_OK &&
                        h->vtable->find_method(h, del_cls, "Invoke", 5u, &m_invoke) ==
                            PROSCENIA_SCRIPT_OK &&
                        m_invoke != PROSCENIA_VM_HANDLE_NULL) {
                        struct JobRanges {
                            int32_t batch_size = 1;
                            int32_t num_jobs = 1;
                            int32_t total_iteration_count = 1;
                            int32_t num_phases = 1;
                            int32_t indices_per_phase = 1;
                            int32_t start_index = 0;
                            int32_t phase = 0;
                            int32_t pad = 0;
                            void* phase_data = nullptr;
                        } ranges{};
                        proscenia_value_t jargs[5]{};
                        jargs[0].kind = PROSCENIA_VAL_PTR;
                        jargs[0].as.ptr = job_data_ptr;
                        jargs[1].kind = PROSCENIA_VAL_PTR;
                        jargs[1].as.ptr = nullptr;
                        jargs[2].kind = PROSCENIA_VAL_PTR;
                        jargs[2].as.ptr = nullptr;
                        jargs[3].kind = PROSCENIA_VAL_PTR;
                        jargs[3].as.ptr = &ranges;
                        jargs[4].kind = PROSCENIA_VAL_I32;
                        jargs[4].as.i32 = 0;
                        char eb[256] = {};
                        proscenia_error_buf_t err{eb, sizeof(eb)};
                        if (h->vtable->invoke_method(h, m_invoke, del_obj, 5u, jargs, nullptr,
                                                     &err) != PROSCENIA_SCRIPT_OK) {
                            log_message(LogLevel::Warning,
                                        std::string("JobsUtility.Schedule warning: ") + eb);
                        }
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto jobs_complete_noop = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                 proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_clip_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !out_res || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* src = self->find_native(extract_native_ptr(h, argv[0]));
        if (src && src->bound_clip && src->bound_clip->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, src->bound_clip->gc_handle, &obj) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_clip = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR || !argv[0].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* src = self->find_native(argv[0].as.ptr);
        if (src && src->bound_clip && src->bound_clip->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
            h->vtable->get_gc_handle_intptr && out_res) {
            void* gc_ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, src->bound_clip->gc_handle, &gc_ptr) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = gc_ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_set_loop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                src->audio_loop = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_loop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* src =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (src && src->audio_loop) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_set_volume = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                src->audio_volume = argv[1].as.f32;
                if (self->audio_volume_cb_) {
                    self->audio_volume_cb_(*src, src->audio_mute ? 0.0f : src->audio_volume);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_volume = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* src =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = src ? src->audio_volume : 1.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_set_pitch = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                src->audio_pitch = argv[1].as.f32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_pitch = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* src =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = src ? src->audio_pitch : 1.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_set_time = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                src->audio_time = argv[1].as.f32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_time = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* src =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = src ? src->audio_time : 0.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_set_mute = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                src->audio_mute = (argv[1].as.b != 0);
                if (self->audio_volume_cb_) {
                    self->audio_volume_cb_(*src, src->audio_mute ? 0.0f : src->audio_volume);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_mute = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* src =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (src && src->audio_mute) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_is_playing = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* src =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (src && src->audio_playing) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_play = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 1) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!src) return PROSCENIA_SCRIPT_OK;
        src->audio_playing = (src->bound_clip != nullptr);
        if (self->audio_play_cb_ && src->bound_clip) {
            const float vol = src->audio_mute ? 0.0f : src->audio_volume;
            self->audio_play_cb_(*src, *src->bound_clip, src->audio_loop, vol, false);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_play_one_shot = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* src = self->find_native(extract_native_ptr(h, argv[0]));
        const auto* clip = self->find_native(extract_native_ptr(h, argv[1]));
        if (!src || !clip) return PROSCENIA_SCRIPT_OK;
        const float scale = (argc >= 3 && argv[2].kind == PROSCENIA_VAL_F32) ? argv[2].as.f32 : 1.0f;
        if (self->audio_play_cb_) {
            const float vol = src->audio_mute ? 0.0f : (src->audio_volume * scale);
            self->audio_play_cb_(*src, *clip, false, vol, true);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_stop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 1) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!src) return PROSCENIA_SCRIPT_OK;
        src->audio_playing = false;
        src->audio_time = 0.0f;
        if (self->audio_stop_cb_) {
            self->audio_stop_cb_(*src);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_pause = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                src->audio_playing = false;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_unpause = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                src->audio_playing = (src->bound_clip != nullptr);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto clip_construct_internal = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                      const proscenia_value_t*, proscenia_value_t* out_res,
                                      proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->create_object ||
            self->cls_audio_clip_ == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object(h, self->cls_audio_clip_, &obj, out_err) == PROSCENIA_SCRIPT_OK &&
            obj != PROSCENIA_VM_HANDLE_NULL) {
            (void)self->attach_native(h, obj, 83, "RuntimeAudioClip");
            if (out_res) out_res->as.obj = obj;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto clip_create_user_sound = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 5) {
            if (auto* clip = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (argv[1].kind == PROSCENIA_VAL_UTF8_VIEW && argv[1].as.utf8.data) {
                    clip->name_utf8.assign(argv[1].as.utf8.data, argv[1].as.utf8.length);
                    clip->name_utf16 = utf8_to_utf16_basic(clip->name_utf8);
                }
                clip->audio_samples = (argv[2].kind == PROSCENIA_VAL_I32) ? argv[2].as.i32 : 0;
                clip->audio_channels = (argv[3].kind == PROSCENIA_VAL_I32) ? argv[3].as.i32 : 2;
                clip->audio_frequency = (argv[4].kind == PROSCENIA_VAL_I32) ? argv[4].as.i32 : 44100;
                if (argc >= 6) {
                    clip->audio_is_stream = (argv[5].kind == PROSCENIA_VAL_BOOL)
                                                ? (argv[5].as.b != 0)
                                                : (argv[5].as.i32 != 0);
                }
                if (clip->audio_frequency > 0) {
                    clip->audio_length = static_cast<float>(clip->audio_samples) /
                                         static_cast<float>(clip->audio_frequency);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto clip_get_length = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* clip =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = clip ? clip->audio_length : 0.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto clip_get_samples = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* clip =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = clip ? clip->audio_samples : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto clip_get_channels = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* clip =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = clip ? clip->audio_channels : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto clip_get_frequency = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* clip =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = clip ? clip->audio_frequency : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto clip_load_state = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 2; // AudioDataLoadState.Loaded
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto legacy_mouse_pos = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            const float p[3]{self ? self->input_.mouse_x : 0.0f,
                             self ? self->input_.mouse_y : 0.0f, 0.0f};
            std::memcpy(argv[0].as.ptr, p, sizeof(p));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_scroll_delta = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            const float d[2]{self ? self->input_.scroll_x : 0.0f,
                             self ? self->input_.scroll_y : 0.0f};
            std::memcpy(argv[0].as.ptr, d, sizeof(d));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_mouse_btn = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int btn = (argc >= 1) ? argv[0].as.i32 : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (self && btn >= 0 && btn < 5 && self->input_.mouse_held[btn]) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_mouse_btn_down = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int btn = (argc >= 1) ? argv[0].as.i32 : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (self && btn >= 0 && btn < 5 && self->input_.mouse_down[btn]) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_mouse_btn_up = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int btn = (argc >= 1) ? argv[0].as.i32 : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (self && btn >= 0 && btn < 5 && self->input_.mouse_up[btn]) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_key_held = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int key = (argc >= 1) ? argv[0].as.i32 : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (self && self->input_.keys_held.contains(key)) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_key_down = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int key = (argc >= 1) ? argv[0].as.i32 : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (self && self->input_.keys_down.contains(key)) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_key_up = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int key = (argc >= 1) ? argv[0].as.i32 : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (self && self->input_.keys_up.contains(key)) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_any_key = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                             proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool any = false;
        if (self) {
            any = !self->input_.keys_held.empty();
            for (bool b : self->input_.mouse_held) any = any || b;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = any ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_empty_span = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        static const char16_t kEmpty[] = u"";
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = kEmpty;
            span->length = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_any_key_down = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                  proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (self && self->input_.any_key_down) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    // Generic UnityEngine.LowLevel.PlayerLoop internal callbacks (Wait: Unity 6000.x uses
    // GetDefaultPlayerLoopInternal / GetCurrentPlayerLoopInternal / SetPlayerLoopInternal).
    auto player_loop_get_current = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                      const proscenia_value_t*, proscenia_value_t* out_res,
                                      proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || !h->vtable->create_object || !h->vtable->create_object_array ||
            !h->vtable->find_method || !h->vtable->invoke_method ||
            !h->vtable->get_serializable_fields || !h->vtable->set_field_data) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (self->cls_player_loop_internal_ == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        const proscenia_vm_class_t sys_type_cls =
            self->resolve_class(h, "mscorlib", "System", "Type");
        proscenia_vm_method_t m_get_type = PROSCENIA_VM_HANDLE_NULL;
        if (sys_type_cls != PROSCENIA_VM_HANDLE_NULL) {
            (void)h->vtable->find_method(h, sys_type_cls, "GetType", 1u, &m_get_type);
        }
        auto resolve_sys_type = [&](const char* aqname) -> proscenia_vm_object_t {
            if (m_get_type == PROSCENIA_VM_HANDLE_NULL || !aqname) return PROSCENIA_VM_HANDLE_NULL;
            proscenia_value_t arg{};
            arg.kind = PROSCENIA_VAL_UTF8_VIEW;
            arg.as.utf8 = {aqname, std::strlen(aqname)};
            proscenia_value_t res{};
            char ebuf[128] = {};
            proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
            if (h->vtable->invoke_method(h, m_get_type, PROSCENIA_VM_HANDLE_NULL, 1u, &arg, &res,
                                         &eb) == PROSCENIA_SCRIPT_OK &&
                res.kind == PROSCENIA_VAL_OBJECT) {
                return res.as.obj;
            }
            return PROSCENIA_VM_HANDLE_NULL;
        };
        // Include one dummy child under PreLateUpdate so callers indexing its subSystemList
        // never see a null array.
        static const char* kPhases[] = {
            nullptr,
            "UnityEngine.PlayerLoop.Initialization, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.EarlyUpdate, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.FixedUpdate, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.PreUpdate, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.Update, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.PreLateUpdate, UnityEngine.CoreModule",
            nullptr,
            "UnityEngine.PlayerLoop.PostLateUpdate, UnityEngine.CoreModule",
        };
        constexpr size_t kCount = sizeof(kPhases) / sizeof(kPhases[0]);
        std::vector<proscenia_vm_object_t> types(kCount, PROSCENIA_VM_HANDLE_NULL);
        for (size_t i = 0; i < kCount; ++i) {
            if (kPhases[i]) {
                types[i] = resolve_sys_type(kPhases[i]);
            }
        }
        // Allocate an unboxed PlayerLoopSystemInternal[kCount] array and populate each element
        // in-place (lc_create_object_array with items==nullptr only allocates the SZArray).
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object_array(h, self->cls_player_loop_internal_, nullptr, kCount,
                                           &arr, out_err) != PROSCENIA_SCRIPT_OK ||
            arr == PROSCENIA_VM_HANDLE_NULL || !h->vtable->get_array_data) {
            return PROSCENIA_SCRIPT_OK;
        }
        const void* raw = nullptr;
        size_t len = 0, esz = 0;
        if (h->vtable->get_array_data(h, arr, &raw, &len, &esz) == PROSCENIA_SCRIPT_OK && raw &&
            len == kCount && esz >= 36u) {
            auto* dst = const_cast<uint8_t*>(static_cast<const uint8_t*>(raw));
            std::memset(dst, 0, len * esz);
            for (size_t i = 0; i < len; ++i) {
                uint8_t* elem = dst + i * esz;
                void* tptr = reinterpret_cast<void*>(static_cast<uintptr_t>(types[i]));
                std::memcpy(elem, &tptr, sizeof(void*));
                int32_t num_sub = 0;
                if (i == 0) num_sub = 7;
                else if (i == 6) num_sub = 1;
                std::memcpy(elem + 32u, &num_sub, sizeof(int32_t));
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = arr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto player_loop_set_current = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_OBJECT ||
            argv[0].as.obj == PROSCENIA_VM_HANDLE_NULL || !h->vtable->get_array_data ||
            !h->vtable->retain_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        const void* raw = nullptr;
        size_t len = 0, esz = 0;
        if (h->vtable->get_array_data(h, argv[0].as.obj, &raw, &len, &esz) != PROSCENIA_SCRIPT_OK ||
            !raw || len == 0 || esz < sizeof(void*) * 2u) {
            return PROSCENIA_SCRIPT_OK;
        }
        // Release old retained delegates before installing the new loop.
        if (h->vtable->release_handle) {
            for (auto& plc : self->player_loop_callbacks_) {
                if (plc.delegate_gc != PROSCENIA_VM_HANDLE_NULL) {
                    h->vtable->release_handle(h, plc.delegate_gc);
                }
            }
        }
        self->player_loop_callbacks_.clear();
        // Unity PlayerLoopSystemInternal layout (64-bit):
        // [0] Type type, [8] UpdateFunction updateDelegate, [16] IntPtr updateFunction,
        // [24] IntPtr loopConditionFunction, [32] int numSubSystems.
        const auto* base = static_cast<const uint8_t*>(raw);
        for (size_t i = 0; i < len; ++i) {
            const uint8_t* elem = base + i * esz;
            void* del_ptr = nullptr;
            std::memcpy(&del_ptr, elem + sizeof(void*), sizeof(void*));
            if (!del_ptr) continue;
            auto del_obj = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(del_ptr));
            proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->retain_handle(h, del_obj, 0, &gh) == PROSCENIA_SCRIPT_OK &&
                gh != PROSCENIA_VM_HANDLE_NULL) {
                self->player_loop_callbacks_.push_back({gh, "loop#" + std::to_string(i)});
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto time_fixed_delta = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                               proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = 0.02f;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto anim_string_to_hash = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t hash = 0;
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
            if (span->begin && span->length > 0) {
                std::string s;
                const auto* u16 = static_cast<const char16_t*>(span->begin);
                for (int32_t i = 0; i < span->length; ++i) {
                    s.push_back(u16[i] < 0x80u ? static_cast<char>(u16[i]) : '?');
                }
                hash = static_cast<int32_t>(unity_string_to_hash(s));
            }
        } else if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
            hash = static_cast<int32_t>(unity_string_to_hash(
                std::string_view(argv[0].as.utf8.data, argv[0].as.utf8.length)));
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = hash;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_get_controller = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR || !argv[0].as.ptr ||
            !h->vtable->get_gc_handle_intptr || !out_res) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* nat = self->find_native(argv[0].as.ptr);
        auto it = nat ? self->animators_.find(nat) : self->animators_.end();
        if (it == self->animators_.end() || !it->second.controller ||
            it->second.controller->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        void* p = nullptr;
        if (h->vtable->get_gc_handle_intptr(h, it->second.controller->gc_handle, &p) ==
            PROSCENIA_SCRIPT_OK) {
            out_res->as.ptr = p;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_get_behaviours = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 || argv[0].kind != PROSCENIA_VAL_PTR || !argv[0].as.ptr ||
            !h->vtable->resolve_handle || !h->vtable->create_object_array) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* nat = self->find_native(argv[0].as.ptr);
        auto it = nat ? self->animators_.find(nat) : self->animators_.end();
        if (it == self->animators_.end() || !it->second.controller) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto cit = self->anim_controllers_.find(it->second.controller);
        if (cit == self->anim_controllers_.end()) return PROSCENIA_SCRIPT_OK;
        std::vector<proscenia_vm_object_t> matched;
        for (const auto* smb : cit->second.behaviours) {
            if (!smb || smb->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
            proscenia_vm_object_t so = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, smb->gc_handle, &so) != PROSCENIA_SCRIPT_OK || !so) {
                continue;
            }
            if (argv[1].kind == PROSCENIA_VAL_OBJECT && argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL &&
                h->vtable->is_instance_of_type) {
                int32_t is_inst = 0;
                if (h->vtable->is_instance_of_type(h, so, argv[1].as.obj, &is_inst) !=
                        PROSCENIA_SCRIPT_OK ||
                    is_inst == 0) {
                    continue;
                }
            }
            matched.push_back(so);
        }
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        if (argv[1].kind == PROSCENIA_VAL_OBJECT && argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL &&
            h->vtable->create_object_array_from_type) {
            (void)h->vtable->create_object_array_from_type(h, argv[1].as.obj, matched.data(),
                                                           matched.size(), &arr, out_err);
        } else {
            (void)h->vtable->create_object_array(h, PROSCENIA_VM_HANDLE_NULL, matched.data(),
                                                 matched.size(), &arr, out_err);
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = arr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_get_layer_count = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t lc = 1;
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR) {
            if (const auto* nat = self->find_native(argv[0].as.ptr)) {
                if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                    lc = std::max<int32_t>(1, static_cast<int32_t>(it->second.layer_weights.size()));
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = lc;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_get_layer_weight = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float w = 1.0f;
        if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR) {
            if (const auto* nat = self->find_native(argv[0].as.ptr)) {
                if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                    const int32_t li = argv[1].as.i32;
                    if (li >= 0 && static_cast<size_t>(li) < it->second.layer_weights.size()) {
                        w = it->second.layer_weights[static_cast<size_t>(li)];
                    } else if (li > 0) {
                        w = 0.0f;
                    }
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = w;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_get_state_info = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        struct RawStateInfo {
            int32_t name = 0;
            int32_t path = 0;
            float norm_time = 0.0f;
            float length = 1.0f;
            float speed = 1.0f;
            float speed_mul = 1.0f;
            int32_t tag = 0;
            int32_t loop = 0;
        };
        // Animator.GetAnimatorStateInfo_Injected(IntPtr self, int layerIndex, int index, out AnimatorStateInfo info)
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            RawStateInfo raw{};
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                if (const auto* nat = self->find_native(argv[0].as.ptr)) {
                    if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                        raw.norm_time = it->second.state_time;
                        if (it->second.controller) {
                            if (auto cit = self->anim_controllers_.find(it->second.controller);
                                cit != self->anim_controllers_.end() &&
                                !cit->second.states.empty()) {
                                const size_t si =
                                    (it->second.cur_state_index >= 0 &&
                                     static_cast<size_t>(it->second.cur_state_index) <
                                         cit->second.states.size())
                                        ? static_cast<size_t>(it->second.cur_state_index)
                                        : 0u;
                                raw.name = static_cast<int32_t>(cit->second.states[si].name_hash);
                                raw.path =
                                    static_cast<int32_t>(cit->second.states[si].full_path_hash);
                                raw.speed = cit->second.states[si].speed;
                            }
                        }
                    }
                }
            }
            std::memcpy(argv[3].as.ptr, &raw, sizeof(raw));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_get_state_info_ret = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        // Fallback for 3-arg GetCurrentAnimatorStateInfo_Injected(self, layerIndex, out info).
        struct RawStateInfo {
            int32_t name = 0;
            int32_t path = 0;
            float norm_time = 0.0f;
            float length = 1.0f;
            float speed = 1.0f;
            float speed_mul = 1.0f;
            int32_t tag = 0;
            int32_t loop = 0;
        };
        (void)h;
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            RawStateInfo raw{};
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                if (const auto* nat = self->find_native(argv[0].as.ptr)) {
                    if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                        raw.norm_time = it->second.state_time;
                    }
                }
            }
            std::memcpy(argv[2].as.ptr, &raw, sizeof(raw));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_get_clip_info = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !h->vtable->create_object ||
            !h->vtable->create_object_array || self->cls_anim_clip_info_ == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        const NativeAssetObject* clip_nat = nullptr;
        if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            if (const auto* nat = self->find_native(argv[0].as.ptr)) {
                if (auto it = self->animators_.find(nat);
                    it != self->animators_.end() && it->second.controller) {
                    if (auto cit = self->anim_controllers_.find(it->second.controller);
                        cit != self->anim_controllers_.end() && !cit->second.clips.empty()) {
                        const size_t idx =
                            (it->second.cur_state_index >= 0 &&
                             static_cast<size_t>(it->second.cur_state_index) <
                                 cit->second.clips.size())
                                ? static_cast<size_t>(it->second.cur_state_index)
                                : 0u;
                        clip_nat = cit->second.clips[idx];
                    }
                }
            }
        }
        std::vector<proscenia_vm_object_t> items;
        if (clip_nat) {
            proscenia_vm_object_t ci = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object(h, self->cls_anim_clip_info_, &ci, out_err) ==
                    PROSCENIA_SCRIPT_OK &&
                ci != PROSCENIA_VM_HANDLE_NULL) {
                size_t need = 0;
                if (h->vtable->get_serializable_fields &&
                    h->vtable->get_serializable_fields(h, self->cls_anim_clip_info_, nullptr, 0,
                                                       &need) == PROSCENIA_SCRIPT_OK &&
                    need > 0) {
                    std::vector<proscenia_field_desc_t> flds(need);
                    if (h->vtable->get_serializable_fields(h, self->cls_anim_clip_info_, flds.data(),
                                                           need, &need) == PROSCENIA_SCRIPT_OK) {
                        for (const auto& f : flds) {
                            if (!f.name) continue;
                            if (std::strcmp(f.name, "m_ClipInstanceID") == 0) {
                                int32_t iid = clip_nat->instance_id;
                                (void)h->vtable->set_field_data(h, ci, f.field_id, f.kind, &iid, 4);
                            } else if (std::strcmp(f.name, "m_Weight") == 0) {
                                float w = 1.0f;
                                (void)h->vtable->set_field_data(h, ci, f.field_id, f.kind, &w, 4);
                            }
                        }
                    }
                }
                items.push_back(ci);
            }
        }
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        (void)h->vtable->create_object_array(h, self->cls_anim_clip_info_, items.data(),
                                             items.size(), &arr, out_err);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = arr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_clip_info_resolve = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !h->vtable->get_gc_handle_intptr || !out_res) {
            return PROSCENIA_SCRIPT_OK;
        }
        const int32_t iid = argv[0].as.i32;
        if (const auto* nat = self->find_by_instance_id(iid);
            nat && nat->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            void* p = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, nat->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = p;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_clip_get_length = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float len = 0.0f;
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR) {
            if (const auto* nat = self->find_native(argv[0].as.ptr)) {
                if (auto it = self->anim_clips_.find(nat); it != self->anim_clips_.end()) {
                    if (it->second.stop_time > it->second.start_time) {
                        len = it->second.stop_time - it->second.start_time;
                    }
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = len;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_clip_get_events = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR || !argv[0].as.ptr ||
            !h->vtable->create_object || !h->vtable->create_object_array ||
            self->cls_animation_event_ == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* nat = self->find_native(argv[0].as.ptr);
        auto it = nat ? self->anim_clips_.find(nat) : self->anim_clips_.end();
        std::vector<proscenia_vm_object_t> items;
        std::vector<proscenia_vm_gc_handle_t> pins;
        if (it != self->anim_clips_.end()) {
            size_t need = 0;
            (void)h->vtable->get_serializable_fields(h, self->cls_animation_event_, nullptr, 0,
                                                     &need);
            std::vector<proscenia_field_desc_t> flds(need);
            if (need > 0) {
                (void)h->vtable->get_serializable_fields(h, self->cls_animation_event_, flds.data(),
                                                         need, &need);
            }
            for (const auto& ev : it->second.events) {
                proscenia_vm_object_t eo = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_object(h, self->cls_animation_event_, &eo, out_err) !=
                        PROSCENIA_SCRIPT_OK ||
                    eo == PROSCENIA_VM_HANDLE_NULL) {
                    continue;
                }
                if (h->vtable->retain_handle) {
                    proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->retain_handle(h, eo, 0, &gh) == PROSCENIA_SCRIPT_OK &&
                        gh != PROSCENIA_VM_HANDLE_NULL) {
                        pins.push_back(gh);
                    }
                }
                for (const auto& f : flds) {
                    if (!f.name) continue;
                    if (std::strcmp(f.name, "m_Time") == 0) {
                        (void)h->vtable->set_field_data(h, eo, f.field_id, f.kind, &ev.time, 4);
                    } else if (std::strcmp(f.name, "m_FunctionName") == 0) {
                        proscenia_utf8_view_t uv{ev.function_name.data(), ev.function_name.size()};
                        (void)h->vtable->set_field_data(h, eo, f.field_id, f.kind, &uv, sizeof(uv));
                    } else if (std::strcmp(f.name, "m_Data") == 0) {
                        proscenia_utf8_view_t uv{ev.string_param.data(), ev.string_param.size()};
                        (void)h->vtable->set_field_data(h, eo, f.field_id, f.kind, &uv, sizeof(uv));
                    } else if (std::strcmp(f.name, "m_FloatParameter") == 0) {
                        (void)h->vtable->set_field_data(h, eo, f.field_id, f.kind, &ev.float_param,
                                                        4);
                    } else if (std::strcmp(f.name, "m_IntParameter") == 0) {
                        (void)h->vtable->set_field_data(h, eo, f.field_id, f.kind, &ev.int_param,
                                                        4);
                    } else if (std::strcmp(f.name, "m_MessageOptions") == 0) {
                        (void)h->vtable->set_field_data(h, eo, f.field_id, f.kind, &ev.msg_options,
                                                        4);
                    }
                }
                items.push_back(eo);
            }
        }
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        (void)h->vtable->create_object_array(h, self->cls_animation_event_, items.data(),
                                             items.size(), &arr, out_err);
        if (h->vtable->release_handle) {
            for (auto gh : pins) h->vtable->release_handle(h, gh);
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = arr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto motion_is_looping = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool loop = true;
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR) {
            if (const auto* nat = self->find_native(argv[0].as.ptr)) {
                if (auto it = self->anim_clips_.find(nat); it != self->anim_clips_.end()) {
                    loop = it->second.looping;
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = loop ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    struct Binding {
        const char* sig;
        proscenia_icall_fn fn;
    };
    const Binding bindings[] = {
        {"UnityEngine.Object::GetOffsetOfInstanceIDInCPlusPlusObject", obj_offset},
        {"UnityEngine.Object::CurrentThreadIsMainThread", obj_main_thread},
        {"UnityEngine.Object::GetName", obj_get_name_str},
        {"UnityEngine.Object::GetName_Injected", obj_get_name},
        {"UnityEngine.Object::SetName", obj_set_name},
        {"UnityEngine.Object::SetName_Injected", obj_set_name},
        {"UnityEngine.Object::set_hideFlags_Injected", tr_noop},
        {"UnityEngine.Object::get_hideFlags_Injected", cam_zero_i32},
        {"UnityEngine.Object::Internal_CloneSingle_Injected", obj_clone_single},
        {"UnityEngine.Object::Internal_CloneSingleWithParent", obj_clone_single_parent},
        {"UnityEngine.Object::Internal_CloneSingleWithParent_Injected",
         obj_clone_single_parent_inj},
        {"UnityEngine.SystemInfo::get_operatingSystemFamily", sysinfo_os_family},
        {"UnityEngine.MonoBehaviour::IsObjectMonoBehaviour", rt_true},
        {"UnityEngine.MonoBehaviour::IsObjectMonoBehaviour_Injected", rt_true},
        {"UnityEngine.MonoBehaviour::StartCoroutineManaged2", mb_start_coroutine},
        {"UnityEngine.MonoBehaviour::StartCoroutineManaged2_Injected", mb_start_coroutine},
        {"UnityEngine.MonoBehaviour::StopCoroutineManaged", mb_stop_coroutine_obj},
        {"UnityEngine.MonoBehaviour::StopCoroutineManaged_Injected", mb_stop_coroutine_obj},
        {"UnityEngine.MonoBehaviour::StopCoroutineFromEnumeratorManaged", mb_stop_coroutine_obj},
        {"UnityEngine.MonoBehaviour::StopCoroutineFromEnumeratorManaged_Injected",
         mb_stop_coroutine_obj},
        {"UnityEngine.MonoBehaviour::StopAllCoroutines", mb_stop_all_coroutines},
        {"UnityEngine.MonoBehaviour::StopAllCoroutines_Injected", mb_stop_all_coroutines},
        {"UnityEngine.Coroutine::ReleaseCoroutine", tr_noop},
        {"UnityEngine.Coroutine::Internal_ReleaseCoroutine", tr_noop},
        {"UnityEngine.Object::DontDestroyOnLoad", tr_noop},
        {"UnityEngine.Object::DontDestroyOnLoad_Injected", obj_dont_destroy_on_load},
        {"UnityEngine.Object::Internal_InstantiateAsyncWithParams_Injected", obj_instantiate_async},
        {"UnityEngine.AsyncOperation::get_isDone_Injected", async_op_is_done},
        {"UnityEngine.AsyncOperation::get_progress_Injected", tr_noop},
        {"UnityEngine.AsyncOperation::InternalSetManagedObject", async_op_set_managed},
        {"UnityEngine.AsyncOperation::InternalDestroy", tr_noop},
        {"Unity.Profiling.LowLevel.Unsafe.ProfilerUnsafeUtility::CreateMarker_Injected",
         profiler_create_marker},
        {"Unity.Profiling.LowLevel.Unsafe.ProfilerUnsafeUtility::BeginSample", tr_noop},
        {"Unity.Profiling.LowLevel.Unsafe.ProfilerUnsafeUtility::EndSample", tr_noop},
        {"Unity.Profiling.ProfilerRecorder::Create_Injected", profiler_recorder_create},
        {"Unity.Profiling.ProfilerRecorder::Control_Injected", tr_noop},
        {"Unity.Profiling.ProfilerRecorder::GetValid_Injected", rt_true},
        {"Unity.Profiling.ProfilerRecorder::GetRunning_Injected", app_get_is_editor},
        {"Unity.Profiling.ProfilerRecorder::GetWrapped_Injected", app_get_is_editor},
        {"Unity.Profiling.ProfilerRecorder::GetCount_Injected", cam_zero_i32},
        {"Unity.Profiling.ProfilerRecorder::GetValueUnitType_Injected", cam_zero_i32},
        {"Unity.Profiling.ProfilerRecorder::GetValueDataType_Injected", cam_zero_i32},
        {"Unity.Profiling.ProfilerRecorder::GetCurrentValue_Injected", cam_zero_i64},
        {"Unity.Profiling.ProfilerRecorder::GetLastValue_Injected", cam_zero_i64},
        {"Unity.Profiling.ProfilerRecorder::GetCurrentValueAsDouble_Injected", input_zero_f64},
        {"Unity.Profiling.ProfilerRecorder::GetLastValueAsDouble_Injected", input_zero_f64},
        {"Unity.Profiling.ProfilerRecorder::GetSampleInternal_Injected", tr_noop},
        {"Unity.Profiling.ProfilerRecorder::CopyTo_List_Injected", cam_zero_i32},
        {"Unity.Profiling.ProfilerRecorder::CopyTo_Pointer_Injected", cam_zero_i32},
        {"Unity.Profiling.LowLevel.Unsafe.ProfilerRecorderHandle::GetDescriptionInternal_Injected",
         tr_noop},
        {"Unity.Profiling.LowLevel.Unsafe.ProfilerRecorderHandle::GetByName__Unmanaged",
         tr_noop},
        {"Unity.Profiling.LowLevel.Unsafe.ProfilerRecorderHandle::GetAvailable_Injected",
         tr_noop},
        {"UnityEngineInternal.Input.NativeInputSystem::set_hasDeviceDiscoveredCallback", tr_noop},
        {"UnityEngineInternal.Input.NativeInputSystem::get_currentTime", input_zero_f64},
        {"UnityEngineInternal.Input.NativeInputSystem::get_currentTimeOffsetToRealtimeSinceStartup",
         input_zero_f64},
        {"UnityEngineInternal.Input.NativeInputSystem::SetPollingFrequency", tr_noop},
        {"UnityEngineInternal.Input.NativeInputSystem::GetPollingFrequency", input_poll_freq},
        {"UnityEngineInternal.Input.NativeInputSystem::AllocateDeviceId", input_alloc_id},
        {"UnityEngineInternal.Input.NativeInputSystem::IOCTL", input_ioctl},
        {"UnityEngineInternal.Input.NativeInputSystem::QueueInputEvent", tr_noop},
        {"UnityEngineInternal.Input.NativeInputSystem::Update", tr_noop},
        {"UnityEngineInternal.Input.NativeInputSystem::get_normalizeScrollWheelDelta",
         app_get_is_playing},
        {"UnityEngineInternal.Input.NativeInputSystem::set_normalizeScrollWheelDelta", tr_noop},
        {"UnityEngineInternal.Input.NativeInputSystem::get_scrollWheelDeltaPerTick", input_f32_one},
        {"Unity.Collections.LowLevel.Unsafe.UnsafeUtility::Malloc", unsafe_malloc},
        {"Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MallocTracked", unsafe_malloc},
        {"Unity.Collections.LowLevel.Unsafe.UnsafeUtility::Free", unsafe_free},
        {"Unity.Collections.LowLevel.Unsafe.UnsafeUtility::FreeTracked", unsafe_free},
        {"Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemClear", unsafe_memclear},
        {"Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemCpy", unsafe_memcpy},
        {"Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemSet", unsafe_memset},
        {"UnityEngine.GameObject::Internal_CreateGameObject", go_internal_create},
        {"UnityEngine.GameObject::Internal_AddComponentWithType", go_add_component},
        {"UnityEngine.GameObject::Internal_AddComponentWithType_Injected", go_add_component},
        {"UnityEngine.GameObject::get_transform", go_get_transform},
        {"UnityEngine.GameObject::get_transform_Injected", go_get_transform_inj},
        {"UnityEngine.GameObject::SetActive", go_set_active},
        {"UnityEngine.GameObject::SetActive_Injected", go_set_active},
        {"UnityEngine.GameObject::Find", go_find},
        {"UnityEngine.GameObject::Find_Injected", go_find_inj},
        {"UnityEngine.GameObject::SendMessage", go_send_message},
        {"UnityEngine.GameObject::SendMessage_Injected", go_send_message},
        {"UnityEngine.GameObject::get_activeSelf", go_get_active},
        {"UnityEngine.GameObject::get_activeSelf_Injected", go_get_active},
        {"UnityEngine.GameObject::get_activeInHierarchy", go_get_active},
        {"UnityEngine.GameObject::get_activeInHierarchy_Injected", go_get_active},
        {"UnityEngine.GameObject::set_layer_Injected", go_set_layer},
        {"UnityEngine.GameObject::get_layer_Injected", go_get_layer},
        {"UnityEngine.Behaviour::set_enabled", beh_set_enabled},
        {"UnityEngine.Behaviour::set_enabled_Injected", beh_set_enabled},
        {"UnityEngine.Behaviour::get_enabled", beh_get_enabled},
        {"UnityEngine.Behaviour::get_enabled_Injected", beh_get_enabled},
        {"UnityEngine.Behaviour::get_isActiveAndEnabled", beh_is_active_enabled},
        {"UnityEngine.Behaviour::get_isActiveAndEnabled_Injected", beh_is_active_enabled},
        {"UnityEngine.Object::MarkDirty", tr_noop},
        {"UnityEngine.Object::MarkDirty_Injected", tr_noop},
        {"UnityEngine.UISystemProfilerApi::BeginSample", tr_noop},
        {"UnityEngine.UISystemProfilerApi::EndSample", tr_noop},
        {"UnityEngine.UISystemProfilerApi::AddMarker", tr_noop},
        {"UnityEngine.UISystemProfilerApi::AddMarker_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::set_hasPopInstruction", tr_noop},
        {"UnityEngine.CanvasRenderer::set_hasPopInstruction_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::get_hasPopInstruction", app_get_is_editor},
        {"UnityEngine.CanvasRenderer::get_hasPopInstruction_Injected", app_get_is_editor},
        {"UnityEngine.CanvasRenderer::get_absoluteDepth", cam_zero_i32},
        {"UnityEngine.CanvasRenderer::get_absoluteDepth_Injected", cam_zero_i32},
        {"UnityEngine.CanvasRenderer::set_cull", cr_set_cull},
        {"UnityEngine.CanvasRenderer::set_cull_Injected", cr_set_cull},
        {"UnityEngine.CanvasRenderer::get_cull", cr_get_cull},
        {"UnityEngine.CanvasRenderer::get_cull_Injected", cr_get_cull},
        {"UnityEngine.CanvasRenderer::set_cullTransparentMesh", cr_set_cull_transparent_mesh},
        {"UnityEngine.CanvasRenderer::set_cullTransparentMesh_Injected",
         cr_set_cull_transparent_mesh},
        {"UnityEngine.CanvasRenderer::get_cullTransparentMesh", cr_get_cull_transparent_mesh},
        {"UnityEngine.CanvasRenderer::get_cullTransparentMesh_Injected",
         cr_get_cull_transparent_mesh},
        {"UnityEngine.CanvasRenderer::Clear", tr_noop},
        {"UnityEngine.CanvasRenderer::Clear_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::SetAlpha", cr_set_alpha},
        {"UnityEngine.CanvasRenderer::SetAlpha_Injected", cr_set_alpha},
        {"UnityEngine.CanvasRenderer::GetAlpha", cr_get_alpha},
        {"UnityEngine.CanvasRenderer::GetAlpha_Injected", cr_get_alpha},
        {"UnityEngine.CanvasRenderer::SetColor", cr_set_color},
        {"UnityEngine.CanvasRenderer::SetColor_Injected", cr_set_color},
        {"UnityEngine.CanvasRenderer::GetColor", cr_get_color},
        {"UnityEngine.CanvasRenderer::GetColor_Injected", cr_get_color},
        {"UnityEngine.CanvasRenderer::SetMaterial_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::SetTexture_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::SetMesh_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::EnableRectClipping_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::DisableRectClipping_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::get_hasRectClipping_Injected", app_get_is_editor},
        {"UnityEngine.CanvasRenderer::get_materialCount", cam_zero_i32},
        {"UnityEngine.CanvasRenderer::get_materialCount_Injected", cam_zero_i32},
        {"UnityEngine.CanvasRenderer::set_materialCount", tr_noop},
        {"UnityEngine.CanvasRenderer::set_materialCount_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::GetMaterial", canvas_null_ptr},
        {"UnityEngine.CanvasRenderer::GetMaterial_Injected", canvas_null_ptr},
        {"UnityEngine.CanvasRenderer::get_popMaterialCount", cam_zero_i32},
        {"UnityEngine.CanvasRenderer::get_popMaterialCount_Injected", cam_zero_i32},
        {"UnityEngine.CanvasRenderer::set_popMaterialCount", tr_noop},
        {"UnityEngine.CanvasRenderer::set_popMaterialCount_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::SetPopMaterial", tr_noop},
        {"UnityEngine.CanvasRenderer::SetPopMaterial_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::GetPopMaterial", canvas_null_ptr},
        {"UnityEngine.CanvasRenderer::GetPopMaterial_Injected", canvas_null_ptr},
        {"UnityEngine.CanvasRenderer::SetMaterial", tr_noop},
        {"UnityEngine.Screen::SetResolution", screen_set_res},
        {"UnityEngine.Screen::SetResolution_Injected", screen_set_res},
        {"UnityEngine.PlayerPrefs::HasKey", prefs_has_key},
        {"UnityEngine.PlayerPrefs::HasKey_Injected", prefs_has_key},
        {"UnityEngine.PlayerPrefs::TrySetInt", prefs_set_int},
        {"UnityEngine.PlayerPrefs::TrySetInt_Injected", prefs_set_int},
        {"UnityEngine.PlayerPrefs::GetInt", prefs_get_int},
        {"UnityEngine.PlayerPrefs::GetInt_Injected", prefs_get_int},
        {"UnityEngine.PlayerPrefs::TrySetFloat", prefs_set_float},
        {"UnityEngine.PlayerPrefs::TrySetFloat_Injected", prefs_set_float},
        {"UnityEngine.PlayerPrefs::GetFloat", prefs_get_float},
        {"UnityEngine.PlayerPrefs::GetFloat_Injected", prefs_get_float},
        {"UnityEngine.PlayerPrefs::DeleteAll", prefs_delete_all},
        {"UnityEngine.PlayerPrefs::Save", tr_noop},
        {"UnityEngine.Camera::set_depth", cam_set_depth},
        {"UnityEngine.Camera::set_depth_Injected", cam_set_depth},
        {"UnityEngine.Camera::get_depth", cam_get_depth},
        {"UnityEngine.Camera::get_depth_Injected", cam_get_depth},
        {"UnityEngine.Camera::set_orthographic", cam_set_ortho},
        {"UnityEngine.Camera::set_orthographic_Injected", cam_set_ortho},
        {"UnityEngine.Camera::get_orthographic", cam_get_ortho},
        {"UnityEngine.Camera::get_orthographic_Injected", cam_get_ortho},
        {"UnityEngine.Camera::set_orthographicSize", cam_set_ortho_sz},
        {"UnityEngine.Camera::set_orthographicSize_Injected", cam_set_ortho_sz},
        {"UnityEngine.Camera::get_orthographicSize", cam_get_ortho_sz},
        {"UnityEngine.Camera::get_orthographicSize_Injected", cam_get_ortho_sz},
        {"UnityEngine.Camera::set_fieldOfView", cam_set_fov},
        {"UnityEngine.Camera::set_fieldOfView_Injected", cam_set_fov},
        {"UnityEngine.Camera::get_fieldOfView", cam_get_fov},
        {"UnityEngine.Camera::get_fieldOfView_Injected", cam_get_fov},
        {"UnityEngine.Camera::set_nearClipPlane", cam_set_near},
        {"UnityEngine.Camera::set_nearClipPlane_Injected", cam_set_near},
        {"UnityEngine.Camera::set_farClipPlane", cam_set_far},
        {"UnityEngine.Camera::set_farClipPlane_Injected", cam_set_far},
        {"UnityEngine.Camera::set_cullingMask", cam_set_culling},
        {"UnityEngine.Camera::set_cullingMask_Injected", cam_set_culling},
        {"UnityEngine.Camera::get_cullingMask", cam_get_culling},
        {"UnityEngine.Camera::get_cullingMask_Injected", cam_get_culling},
        {"UnityEngine.Camera::set_clearFlags", cam_set_clear},
        {"UnityEngine.Camera::set_clearFlags_Injected", cam_set_clear},
        {"UnityEngine.Camera::get_clearFlags", cam_get_clear},
        {"UnityEngine.Camera::get_clearFlags_Injected", cam_get_clear},
        {"UnityEngine.Camera::set_backgroundColor", cam_set_bg},
        {"UnityEngine.Camera::set_backgroundColor_Injected", cam_set_bg},
        {"UnityEngine.Camera::get_backgroundColor", cam_get_bg},
        {"UnityEngine.Camera::get_backgroundColor_Injected", cam_get_bg},
        {"UnityEngine.Camera::set_allowHDR", cam_set_f32},
        {"UnityEngine.Camera::set_allowHDR_Injected", cam_set_f32},
        {"UnityEngine.Camera::set_allowMSAA", cam_set_f32},
        {"UnityEngine.Camera::set_allowMSAA_Injected", cam_set_f32},
        {"UnityEngine.Camera::set_useOcclusionCulling", cam_set_f32},
        {"UnityEngine.Camera::set_useOcclusionCulling_Injected", cam_set_f32},
        {"UnityEngine.Camera::Render", tr_noop},
        {"UnityEngine.Camera::get_targetTexture", cam_get_target_tex_obj},
        {"UnityEngine.Camera::get_targetTexture_Injected", null_ptr},
        {"UnityEngine.Camera::set_targetTexture", cam_set_target_tex},
        {"UnityEngine.Camera::set_targetTexture_Injected", cam_set_f32},
        {"UnityEngine.Camera::get_depthTextureMode_Injected", cam_zero_i32},
        {"UnityEngine.Camera::set_depthTextureMode_Injected", cam_set_f32},
        {"UnityEngine.Camera::get_renderingPath_Injected", cam_zero_i32},
        {"UnityEngine.Camera::set_renderingPath_Injected", cam_set_f32},
        {"UnityEngine.Camera::get_aspect_Injected", cam_aspect},
        {"UnityEngine.Camera::set_aspect_Injected", cam_set_f32},
        {"UnityEngine.Camera::get_rect", cam_get_rect},
        {"UnityEngine.Camera::get_rect_Injected", cam_get_rect},
        {"UnityEngine.Camera::set_rect", cam_set_rect},
        {"UnityEngine.Camera::set_rect_Injected", cam_set_rect},
        {"UnityEngine.Camera::get_pixelRect", cam_get_pixel_rect},
        {"UnityEngine.Camera::get_pixelRect_Injected", cam_get_pixel_rect},
        {"UnityEngine.Camera::get_pixelWidth", cam_get_pixel_w},
        {"UnityEngine.Camera::get_pixelWidth_Injected", cam_get_pixel_w},
        {"UnityEngine.Camera::get_pixelHeight", cam_get_pixel_h},
        {"UnityEngine.Camera::get_pixelHeight_Injected", cam_get_pixel_h},
        {"UnityEngine.Camera::ScreenPointToRay", cam_screen_point_to_ray},
        {"UnityEngine.Camera::ScreenPointToRay_Injected", cam_screen_point_to_ray},
        {"UnityEngine.Camera::get_targetDisplay", cam_zero_i32},
        {"UnityEngine.Camera::get_targetDisplay_Injected", cam_zero_i32},
        {"UnityEngine.Canvas::get_targetDisplay", cam_zero_i32},
        {"UnityEngine.Canvas::get_targetDisplay_Injected", cam_zero_i32},
        {"UnityEngine.Camera::ScreenToViewportPoint", cam_screen_to_viewport},
        {"UnityEngine.Camera::ScreenToViewportPoint_Injected", cam_screen_to_viewport},
        {"UnityEngine.Camera::ViewportToScreenPoint", cam_viewport_to_screen},
        {"UnityEngine.Camera::ViewportToScreenPoint_Injected", cam_viewport_to_screen},
        {"UnityEngine.Camera::WorldToScreenPoint", cam_world_to_screen},
        {"UnityEngine.Camera::WorldToScreenPoint_Injected", cam_world_to_screen},
        {"UnityEngine.Camera::ScreenToWorldPoint", cam_screen_to_world},
        {"UnityEngine.Camera::ScreenToWorldPoint_Injected", cam_screen_to_world},
        {"UnityEngine.Camera::WorldToViewportPoint", cam_world_to_viewport},
        {"UnityEngine.Camera::WorldToViewportPoint_Injected", cam_world_to_viewport},
        {"UnityEngine.Camera::ViewportToWorldPoint", cam_viewport_to_world},
        {"UnityEngine.Camera::ViewportToWorldPoint_Injected", cam_viewport_to_world},
        {"UnityEngine.Profiling.Profiler::get_usedHeapSize", cam_zero_i32},
        {"UnityEngine.Profiling.Profiler::get_usedHeapSizeLong", zero_i64},
        {"UnityEngine.Profiling.Profiler::GetMonoUsedSize", cam_zero_i32},
        {"UnityEngine.Profiling.Profiler::GetMonoUsedSizeLong", zero_i64},
        {"UnityEngine.Profiling.Profiler::GetMonoHeapSize", cam_zero_i32},
        {"UnityEngine.Profiling.Profiler::GetMonoHeapSizeLong", zero_i64},
        {"UnityEngine.Profiling.Profiler::GetTotalAllocatedMemory", cam_zero_i32},
        {"UnityEngine.Profiling.Profiler::GetTotalAllocatedMemoryLong", zero_i64},
        {"UnityEngine.Profiling.Profiler::GetTotalReservedMemory", cam_zero_i32},
        {"UnityEngine.Profiling.Profiler::GetTotalReservedMemoryLong", zero_i64},
        {"UnityEngine.Profiling.Profiler::GetTotalUnusedReservedMemory", cam_zero_i32},
        {"UnityEngine.Profiling.Profiler::GetTotalUnusedReservedMemoryLong", zero_i64},
        {"UnityEngine.Profiling.Profiler::GetAllocatedMemoryForGraphicsDriver", zero_i64},
        {"UnityEngine.Physics2D::GetRayIntersectionAll_Internal", physics2d_empty_hits},
        {"UnityEngine.Physics2D::GetRayIntersectionAll_Internal_Injected", physics2d_empty_hits},
        {"UnityEngine.Camera::GetAllCamerasCount", cam_zero_i32},
        {"UnityEngine.Camera::GetAllCamerasImpl", cam_zero_i32},
        {"UnityEngine.Camera::get_currentInternal", canvas_null_ptr},
        {"UnityEngine.Camera::get_currentInternal_Injected", canvas_null_ptr},
        {"UnityEngine.Camera::SetupCurrent", tr_noop},
        {"UnityEngine.Camera::SetupCurrent_Injected", tr_noop},
        {"UnityEngine.Screen::get_width", screen_w},
        {"UnityEngine.Screen::get_height", screen_h},
        {"UnityEngine.Screen::get_dpi", screen_dpi},
        {"UnityEngine.Screen::get_fullScreen", screen_get_fs},
        {"UnityEngine.Screen::set_fullScreen", screen_set_fs},
        {"UnityEngine.Screen::get_fullScreenMode", screen_fs_mode},
        {"UnityEngine.Screen::set_fullScreenMode", screen_set_fs_mode},
        {"UnityEngine.Screen::get_fullScreenMode_Injected", screen_fs_mode},
        {"UnityEngine.Screen::set_fullScreenMode_Injected", screen_set_fs_mode},
        {"UnityEngine.Screen::get_currentResolution_Injected", screen_cur_res},
        {"UnityEngine.Canvas::get_worldCamera", canvas_get_world_camera_obj},
        {"UnityEngine.Canvas::get_worldCamera_Injected", canvas_get_world_camera},
        {"UnityEngine.Canvas::set_worldCamera_Injected", canvas_set_world_camera},
        {"UnityEngine.Canvas::get_renderMode", canvas_get_render_mode},
        {"UnityEngine.Canvas::get_renderMode_Injected", canvas_get_render_mode},
        {"UnityEngine.Canvas::set_renderMode_Injected", canvas_set_render_mode},
        {"UnityEngine.Canvas::get_sortingOrder", canvas_get_sorting_order},
        {"UnityEngine.Canvas::get_sortingOrder_Injected", canvas_get_sorting_order},
        {"UnityEngine.Canvas::set_sortingOrder", canvas_set_sorting_order},
        {"UnityEngine.Canvas::set_sortingOrder_Injected", canvas_set_sorting_order},
        {"UnityEngine.Canvas::get_sortingLayerID", canvas_get_sorting_layer_id},
        {"UnityEngine.Canvas::get_sortingLayerID_Injected", canvas_get_sorting_layer_id},
        {"UnityEngine.Canvas::set_sortingLayerID", canvas_set_sorting_layer_id},
        {"UnityEngine.Canvas::set_sortingLayerID_Injected", canvas_set_sorting_layer_id},
        {"UnityEngine.Canvas::get_additionalShaderChannels", canvas_get_additional_shader_channels},
        {"UnityEngine.Canvas::get_additionalShaderChannels_Injected",
         canvas_get_additional_shader_channels},
        {"UnityEngine.Canvas::set_additionalShaderChannels", canvas_set_additional_shader_channels},
        {"UnityEngine.Canvas::set_additionalShaderChannels_Injected",
         canvas_set_additional_shader_channels},
        {"UnityEngine.Canvas::get_targetDisplay", cam_zero_i32},
        {"UnityEngine.Canvas::get_targetDisplay_Injected", cam_zero_i32},
        {"UnityEngine.Canvas::get_overrideSorting", canvas_get_override_sorting},
        {"UnityEngine.Canvas::get_overrideSorting_Injected", canvas_get_override_sorting},
        {"UnityEngine.Canvas::set_overrideSorting", canvas_set_override_sorting},
        {"UnityEngine.Canvas::set_overrideSorting_Injected", canvas_set_override_sorting},
        {"UnityEngine.Canvas::get_pixelPerfect_Injected", app_get_is_editor},
        {"UnityEngine.Canvas::set_pixelPerfect_Injected", tr_noop},
        {"UnityEngine.Canvas::get_planeDistance_Injected", canvas_one_f32},
        {"UnityEngine.Canvas::set_planeDistance_Injected", tr_noop},
        {"UnityEngine.Canvas::get_scaleFactor", canvas_one_f32},
        {"UnityEngine.Canvas::get_scaleFactor_Injected", canvas_one_f32},
        {"UnityEngine.Canvas::set_scaleFactor", tr_noop},
        {"UnityEngine.Canvas::set_scaleFactor_Injected", tr_noop},
        {"UnityEngine.Canvas::get_referencePixelsPerUnit", canvas_one_f32},
        {"UnityEngine.Canvas::get_referencePixelsPerUnit_Injected", canvas_one_f32},
        {"UnityEngine.Canvas::set_referencePixelsPerUnit", tr_noop},
        {"UnityEngine.Canvas::set_referencePixelsPerUnit_Injected", tr_noop},
        {"UnityEngine.Canvas::get_isRootCanvas", canvas_get_is_root},
        {"UnityEngine.Canvas::get_isRootCanvas_Injected", canvas_get_is_root},
        {"UnityEngine.Canvas::get_rootCanvas", canvas_get_root},
        {"UnityEngine.Canvas::get_rootCanvas_Injected", canvas_get_root},
        {"UnityEngine.Canvas::get_renderingDisplaySize_Injected", canvas_display_size},
        {"UnityEngine.Canvas::GetDefaultCanvasMaterial", canvas_default_mat},
        {"UnityEngine.Canvas::GetETC1SupportedCanvasMaterial", canvas_default_mat},
        {"UnityEngine.Canvas::ForceUpdateCanvases", tr_noop},
        {"UnityEngine.CanvasGroup::get_alpha", cg_get_alpha},
        {"UnityEngine.CanvasGroup::get_alpha_Injected", cg_get_alpha},
        {"UnityEngine.CanvasGroup::set_alpha", cg_set_alpha},
        {"UnityEngine.CanvasGroup::set_alpha_Injected", cg_set_alpha},
        {"UnityEngine.CanvasGroup::get_interactable", cg_get_interact},
        {"UnityEngine.CanvasGroup::get_interactable_Injected", cg_get_interact},
        {"UnityEngine.CanvasGroup::set_interactable", cg_set_interact},
        {"UnityEngine.CanvasGroup::set_interactable_Injected", cg_set_interact},
        {"UnityEngine.CanvasGroup::get_blocksRaycasts", cg_get_blocks},
        {"UnityEngine.CanvasGroup::get_blocksRaycasts_Injected", cg_get_blocks},
        {"UnityEngine.CanvasGroup::set_blocksRaycasts", cg_set_blocks},
        {"UnityEngine.CanvasGroup::set_blocksRaycasts_Injected", cg_set_blocks},
        {"UnityEngine.CanvasGroup::get_ignoreParentGroups", app_get_is_editor},
        {"UnityEngine.CanvasGroup::get_ignoreParentGroups_Injected", app_get_is_editor},
        {"UnityEngine.CanvasGroup::set_ignoreParentGroups", tr_noop},
        {"UnityEngine.CanvasGroup::set_ignoreParentGroups_Injected", tr_noop},
        {"UnityEngine.Component::get_transform", go_get_transform},
        {"UnityEngine.Component::get_transform_Injected", go_get_transform_inj},
        {"UnityEngine.Component::get_gameObject", comp_get_game_object},
        {"UnityEngine.Component::get_gameObject_Injected", comp_get_game_object_inj},
        {"UnityEngine.Component::GetComponentsForListInternal", comp_get_components_list},
        {"UnityEngine.Component::GetComponentsForListInternal_Injected", comp_get_components_list},
        {"UnityEngine.GameObject::GetComponentsForListInternal", comp_get_components_list},
        {"UnityEngine.GameObject::GetComponentsForListInternal_Injected", comp_get_components_list},
        {"UnityEngine.GameObject::GetComponentsInternal", go_get_components_internal},
        {"UnityEngine.GameObject::GetComponentsInternal_Injected", go_get_components_internal},
        {"UnityEngine.GameObject::GetComponent_Injected", go_get_comp_inj},
        {"UnityEngine.GameObject::GetComponentInParent_Injected", go_get_comp_parent_inj},
        {"UnityEngine.GameObject::GetComponentInChildren_Injected", go_get_comp_child_inj},
        {"UnityEngine.GameObject::TryGetComponentFastPath_Injected", go_get_comp_fast_path},
        {"UnityEngine.GameObject::GetComponentFastPath", go_get_comp_fast_path},
        {"UnityEngine.GameObject::GetComponentFastPath_Injected", go_get_comp_fast_path},
        {"UnityEngine.Component::GetComponentFastPath", go_get_comp_fast_path},
        {"UnityEngine.Component::GetComponentFastPath_Injected", go_get_comp_fast_path},
        {"UnityEngine.Transform::SetParent", tr_set_parent},
        {"UnityEngine.Transform::SetParent_Injected", tr_set_parent},
        {"UnityEngine.Transform::get_parent", tr_get_parent_obj},
        {"UnityEngine.Transform::get_parent_Injected", tr_get_parent_inj},
        {"UnityEngine.Transform::GetParent", tr_get_parent_obj},
        {"UnityEngine.Transform::GetParent_Injected", tr_get_parent_inj},
        {"UnityEngine.Transform::get_localToWorldMatrix_Injected", tr_get_local_to_world},
        {"UnityEngine.Transform::get_worldToLocalMatrix_Injected", tr_get_world_to_local},
        {"UnityEngine.Transform::InverseTransformPoint_Injected", tr_inverse_transform_point},
        {"UnityEngine.Transform::TransformPoint_Injected", tr_transform_point},
        {"UnityEngine.Transform::IsChildOf", tr_is_child_of},
        {"UnityEngine.Transform::IsChildOf_Injected", tr_is_child_of},
        {"UnityEngine.Transform::set_parent_Injected", tr_set_parent},
        {"UnityEngine.Transform::get_hasChanged", app_get_is_editor},
        {"UnityEngine.Transform::get_hasChanged_Injected", app_get_is_editor},
        {"UnityEngine.Transform::set_hasChanged", tr_noop},
        {"UnityEngine.Transform::set_hasChanged_Injected", tr_noop},
        {"UnityEngine.Transform::get_childCount", tr_get_child_count},
        {"UnityEngine.Transform::get_childCount_Injected", tr_get_child_count},
        {"UnityEngine.Transform::GetChild", tr_get_child_obj},
        {"UnityEngine.Transform::GetChild_Injected", tr_get_child},
        {"UnityEngine.Transform::DetachChildren", tr_detach_children},
        {"UnityEngine.Transform::DetachChildren_Injected", tr_detach_children},
        {"UnityEngine.Transform::FindRelativeTransformWithPath", tr_find_relative_obj},
        {"UnityEngine.Transform::FindRelativeTransformWithPath_Injected", tr_find_relative_inj},
        {"UnityEngine.Transform::GetSiblingIndex_Injected", tr_get_sibling_index},
        {"UnityEngine.Transform::SetSiblingIndex", tr_set_sibling_index},
        {"UnityEngine.Transform::SetSiblingIndex_Injected", tr_set_sibling_index},
        {"UnityEngine.Transform::SetAsFirstSibling", tr_set_as_first_sibling},
        {"UnityEngine.Transform::SetAsFirstSibling_Injected", tr_set_as_first_sibling},
        {"UnityEngine.Transform::SetAsLastSibling", tr_set_as_last_sibling},
        {"UnityEngine.Transform::SetAsLastSibling_Injected", tr_set_as_last_sibling},
        {"UnityEngine.Transform::get_root_Injected", tr_get_root},
        {"UnityEngine.Transform::set_localPosition", tr_set_local_pos},
        {"UnityEngine.Transform::set_localPosition_Injected", tr_set_local_pos},
        {"UnityEngine.Transform::get_localPosition_Injected", tr_get_local_pos},
        {"UnityEngine.Transform::set_position_Injected", tr_set_vec3},
        {"UnityEngine.Transform::get_position", tr_noop},
        {"UnityEngine.Transform::get_position_Injected", tr_get_vec3},
        {"UnityEngine.Transform::set_rotation_Injected", tr_set_quat},
        {"UnityEngine.Transform::get_rotation_Injected", tr_get_quat},
        {"UnityEngine.Transform::set_localRotation_Injected", tr_set_quat},
        {"UnityEngine.Transform::get_localRotation_Injected", tr_get_quat},
        {"UnityEngine.Transform::set_localScale_Injected", tr_set_scale},
        {"UnityEngine.Transform::get_localScale_Injected", tr_get_scale},
        {"UnityEngine.Transform::get_lossyScale_Injected", tr_get_lossy_scale},
        {"UnityEngine.RectTransform::get_anchorMin_Injected", rt_get_anchor_min},
        {"UnityEngine.RectTransform::set_anchorMin_Injected", rt_set_anchor_min},
        {"UnityEngine.RectTransform::get_anchorMax_Injected", rt_get_anchor_max},
        {"UnityEngine.RectTransform::set_anchorMax_Injected", rt_set_anchor_max},
        {"UnityEngine.RectTransform::get_anchoredPosition_Injected", rt_get_anchored_pos},
        {"UnityEngine.RectTransform::set_anchoredPosition_Injected", rt_set_anchored_pos},
        {"UnityEngine.RectTransform::get_sizeDelta_Injected", rt_get_size_delta},
        {"UnityEngine.RectTransform::set_sizeDelta_Injected", rt_set_size_delta},
        {"UnityEngine.RectTransform::get_pivot_Injected", rt_get_pivot},
        {"UnityEngine.RectTransform::set_pivot_Injected", rt_set_pivot},
        {"UnityEngine.RectTransform::get_rect_Injected", rt_get_rect},
        {"UnityEngine.RectTransformUtility::PointInRectangle", rt_point_in_rect},
        {"UnityEngine.RectTransformUtility::PointInRectangle_Injected", rt_point_in_rect},
        {"UnityEngine.RectTransform::set_sendChildDimensionsChange", tr_noop},
        {"UnityEngine.RectTransform::set_sendChildDimensionsChange_Injected", tr_noop},
        {"UnityEngine.RectTransform::get_sendChildDimensionsChange", app_get_is_editor},
        {"UnityEngine.RectTransform::get_sendChildDimensionsChange_Injected", app_get_is_editor},
        {"UnityEngine.RectTransform::ForceUpdateRectTransforms_Injected", tr_noop},
        {"UnityEngine.Sprite::get_pixelsPerUnit", sprite_get_ppu},
        {"UnityEngine.Sprite::get_pixelsPerUnit_Injected", sprite_get_ppu},
        {"UnityEngine.Sprite::CreateSprite_Injected", sprite_create_inj},
        {"UnityEngine.Sprite::get_rect_Injected", sprite_get_rect},
        {"UnityEngine.Sprite::GetTextureRect_Injected", sprite_get_rect},
        {"UnityEngine.Sprite::get_border_Injected", sprite_get_border},
        {"UnityEngine.Sprite::get_pivot_Injected", sprite_get_pivot},
        {"UnityEngine.Sprite::get_texture", sprite_get_texture_obj},
        {"UnityEngine.Sprite::get_texture_Injected", sprite_get_texture},
        {"UnityEngine.Object::get_hideFlags", zero_i32},
        {"UnityEngine.Object::set_hideFlags", tr_noop},
        {"UnityEngine.Object::Destroy", obj_destroy},
        {"UnityEngine.Object::DestroyImmediate", obj_destroy},
        {"UnityEngine.QualitySettings::get_activeColorSpace", quality_active_color_space},
        {"UnityEngine.QualitySettings::GetQualityLevel", cam_zero_i32},
        {"UnityEngine.QualitySettings::SetQualityLevel", tr_noop},
        {"UnityEngine.QualitySettings::get_vSyncCount", cam_zero_i32},
        {"UnityEngine.QualitySettings::set_vSyncCount", tr_noop},
        {"UnityEngine.QualitySettings::get_antiAliasing", cam_zero_i32},
        {"UnityEngine.QualitySettings::set_antiAliasing", tr_noop},
        {"UnityEngine.TextCore.LowLevel.FontEngine::LoadFontFace_With_Size_and_FaceIndex_FromFont_Internal",
         font_engine_unsupported},
        {"UnityEngine.TextCore.LowLevel.FontEngine::LoadFontFace_With_Size_FromFont_Internal",
         font_engine_unsupported},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetGraphicsFormat_Native_TextureFormat",
         gfx_rt_format},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetGraphicsFormat_Native_RenderTextureFormat",
         gfx_rt_format},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetDepthStencilFormatFromBitsLegacy_Native",
         gfx_depth_from_bits},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsSRGBFormat", gfx_is_srgb},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsDepthStencilFormat",
         gfx_is_depth_stencil},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsDepthFormat",
         gfx_is_depth_stencil},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsStencilFormat",
         app_get_is_editor},
        {"UnityEngine.SystemInfo::GetCompatibleFormat", sysinfo_compatible_fmt},
        {"UnityEngine.SystemInfo::IsFormatSupported", sysinfo_format_supported},
        {"UnityEngine.SystemInfo::GetGraphicsDeviceType", sysinfo_gfx_device_type},
        {"UnityEngine.SystemInfo::GetGraphicsDeviceVendor", sysinfo_gpu_name_str},
        {"UnityEngine.SystemInfo::GetGraphicsDeviceVendor_Injected", sysinfo_vendor},
        {"UnityEngine.SystemInfo::GetGraphicsDeviceName", sysinfo_gpu_name_str},
        {"UnityEngine.SystemInfo::GetGraphicsDeviceName_Injected", sysinfo_gpu_name},
        {"UnityEngine.SystemInfo::GetGraphicsDeviceVersion", sysinfo_gpu_name_str},
        {"UnityEngine.SystemInfo::GetGraphicsDeviceVersion_Injected", sysinfo_gpu_ver},
        {"UnityEngine.SystemInfo::GetGraphicsShaderLevel", sysinfo_shader_level},
        {"UnityEngine.SystemInfo::SupportsComputeShaders", rt_true},
        {"UnityEngine.SystemInfo::SupportsInstancing", rt_true},
        {"UnityEngine.Graphics::Internal_GetMaxDrawMeshInstanceCount", gfx_max_instances},
        {"UnityEngine.Graphics::get_activeTier", cam_zero_i32},
        {"UnityEngine.Graphics::set_activeTier", tr_noop},
        {"UnityEngine.SystemInfo::GetDeviceModel", sysinfo_gpu_name_str},
        {"UnityEngine.SystemInfo::GetDeviceModel_Injected", sysinfo_gpu_name},
        {"UnityEngine.SystemInfo::GetOperatingSystem", sysinfo_gpu_name_str},
        {"UnityEngine.SystemInfo::GetOperatingSystem_Injected", sysinfo_vendor},
        {"UnityEngine.SystemInfo::GetProcessorType", sysinfo_gpu_name_str},
        {"UnityEngine.SystemInfo::GetProcessorType_Injected", sysinfo_vendor},
        {"UnityEngine.SystemInfo::SupportsRenderTextureFormat", rt_true},
        {"UnityEngine.SystemInfo::SupportsTextureFormat", rt_true},
        {"UnityEngine.SystemInfo::GetMaxTextureSize", sysinfo_max_tex_size},
        {"UnityEngine.SystemInfo::get_systemMemorySize", sysinfo_mem_mb},
        {"UnityEngine.SystemInfo::GetPhysicalMemoryMB", sysinfo_mem_mb},
        {"UnityEngine.SystemInfo::get_graphicsMemorySize", sysinfo_vram_mb},
        {"UnityEngine.SystemInfo::GetGraphicsMemorySize", sysinfo_vram_mb},
        {"UnityEngine.SystemInfo::get_maxGraphicsBufferSize", sysinfo_max_gfx_buf},
        {"UnityEngine.SystemInfo::MaxGraphicsBufferSize", sysinfo_max_gfx_buf},
        {"UnityEngine.Quaternion::Internal_ToEulerRad", quat_to_euler_rad},
        {"UnityEngine.Quaternion::Internal_ToEulerRad_Injected", quat_to_euler_rad},
        {"UnityEngine.Quaternion::Internal_FromEulerRad", quat_from_euler_rad},
        {"UnityEngine.Quaternion::Internal_FromEulerRad_Injected", quat_from_euler_rad},
        {"UnityEngine.Cursor::SetCursor", tr_noop},
        {"UnityEngine.Cursor::SetCursor_Injected", tr_noop},
        {"UnityEngine.Cursor::get_lockState", cam_zero_i32},
        {"UnityEngine.Cursor::set_lockState", tr_noop},
        {"UnityEngine.Cursor::get_visible", rt_true},
        {"UnityEngine.Cursor::set_visible", tr_noop},
        {"UnityEngine.SystemInfo::UsesReversedZBuffer", app_get_is_editor},
        {"UnityEngine.SystemInfo::HasHiddenSurfaceRemovalOnGPU", app_get_is_editor},
        {"UnityEngine.RenderTexture::Internal_Create", rt_internal_create},
        {"UnityEngine.RenderTexture::GetTemporary_Internal", rt_get_temporary_obj},
        {"UnityEngine.RenderTexture::INTERNAL_CALL_GetTemporary_Internal", rt_get_temporary_obj},
        {"UnityEngine.RenderTexture::GetTemporary_Internal_Injected", rt_get_temporary_inj},
        {"UnityEngine.RenderTexture::ReleaseTemporary", rt_noop},
        {"UnityEngine.RenderTexture::ReleaseTemporary_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_width", rt_set_width},
        {"UnityEngine.RenderTexture::set_width_Injected", rt_set_width},
        {"UnityEngine.RenderTexture::get_width", rt_get_width},
        {"UnityEngine.RenderTexture::get_width_Injected", rt_get_width},
        {"UnityEngine.RenderTexture::set_height", rt_set_height},
        {"UnityEngine.RenderTexture::set_height_Injected", rt_set_height},
        {"UnityEngine.RenderTexture::get_height", rt_get_height},
        {"UnityEngine.RenderTexture::get_height_Injected", rt_get_height},
        {"UnityEngine.RenderTexture::set_format", rt_set_gfx_fmt},
        {"UnityEngine.RenderTexture::get_format", rt_get_gfx_fmt},
        {"UnityEngine.RenderTexture::set_graphicsFormat_Injected", rt_set_gfx_fmt},
        {"UnityEngine.RenderTexture::SetColorFormat_Injected", rt_set_gfx_fmt},
        {"UnityEngine.RenderTexture::set_depth", rt_set_depth_fmt},
        {"UnityEngine.RenderTexture::get_depth", rt_get_depth_fmt},
        {"UnityEngine.RenderTexture::set_depthStencilFormat_Injected", rt_set_depth_fmt},
        {"UnityEngine.RenderTexture::SetMipMapCount_Injected", rt_set_mip_count},
        {"UnityEngine.RenderTexture::set_useMipMap", rt_noop},
        {"UnityEngine.RenderTexture::set_useMipMap_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_autoGenerateMips", rt_noop},
        {"UnityEngine.RenderTexture::set_autoGenerateMips_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_antiAliasing", rt_noop},
        {"UnityEngine.RenderTexture::set_antiAliasing_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_dimension", rt_noop},
        {"UnityEngine.RenderTexture::set_dimension_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_volumeDepth", rt_noop},
        {"UnityEngine.RenderTexture::set_volumeDepth_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_enableRandomWrite", rt_noop},
        {"UnityEngine.RenderTexture::set_enableRandomWrite_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_bindTextureMS", rt_noop},
        {"UnityEngine.RenderTexture::set_bindTextureMS_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_useDynamicScale", rt_noop},
        {"UnityEngine.RenderTexture::set_useDynamicScale_Injected", rt_noop},
        {"UnityEngine.RenderTexture::SetSRGBReadWrite", rt_noop},
        {"UnityEngine.RenderTexture::SetSRGBReadWrite_Injected", rt_noop},
        {"UnityEngine.RenderTexture::SetShadowSamplingMode_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_memorylessMode", rt_noop},
        {"UnityEngine.RenderTexture::set_memorylessMode_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_vrUsage", rt_noop},
        {"UnityEngine.RenderTexture::set_vrUsage_Injected", rt_noop},
        {"UnityEngine.RenderTexture::GetActive", null_obj},
        {"UnityEngine.RenderTexture::SetActive", tr_noop},
        {"UnityEngine.RenderTexture::Create", rt_true},
        {"UnityEngine.RenderTexture::Create_Injected", rt_true},
        {"UnityEngine.RenderTexture::Release", rt_noop},
        {"UnityEngine.RenderTexture::Release_Injected", rt_noop},
        {"UnityEngine.RenderTexture::IsCreated", rt_true},
        {"UnityEngine.RenderTexture::IsCreated_Injected", rt_true},
        {"UnityEngine.RenderTexture::DiscardContents", rt_noop},
        {"UnityEngine.RenderTexture::MarkRestoreExpected", rt_noop},
        {"UnityEngine.RenderTexture::GenerateMips", rt_noop},
        {"UnityEngine.RenderTexture::INTERNAL_CALL_SetRenderTextureDescriptor", rt_noop},
        {"UnityEngine.RenderTexture::SetRenderTextureDescriptor_Injected", rt_noop},
        {"UnityEngine.RenderTexture::INTERNAL_CALL_GetDescriptor", rt_noop},
        {"UnityEngine.RenderTexture::GetDescriptor_Injected", rt_noop},
        {"UnityEngine.RenderTexture::GetColorBuffer", tr_noop},
        {"UnityEngine.RenderTexture::GetColorBuffer_Injected", tr_noop},
        {"UnityEngine.RenderTexture::GetDepthBuffer", tr_noop},
        {"UnityEngine.RenderTexture::GetDepthBuffer_Injected", tr_noop},
        {"UnityEngine.Graphics::SetRenderTargetImpl", tr_noop},
        {"UnityEngine.Graphics::SetRenderTargetImpl_Injected", tr_noop},
        {"UnityEngine.GL::GLClear", tr_noop},
        {"UnityEngine.GL::PushMatrix", tr_noop},
        {"UnityEngine.GL::PopMatrix", tr_noop},
        {"UnityEngine.GL::LoadOrtho", tr_noop},
        {"UnityEngine.GL::LoadPixelMatrix", tr_noop},
        {"UnityEngine.GL::LoadProjectionMatrix_Injected", tr_noop},
        {"UnityEngine.GL::MultMatrix_Injected", tr_noop},
        {"UnityEngine.GL::SetViewMatrix_Injected", tr_noop},
        {"UnityEngine.GL::Begin", tr_noop},
        {"UnityEngine.GL::End", tr_noop},
        {"UnityEngine.GL::Vertex3", tr_noop},
        {"UnityEngine.GL::TexCoord2", tr_noop},
        {"UnityEngine.GL::Color_Injected", tr_noop},
        {"UnityEngine.Graphics::Internal_DrawMeshNow1_Injected", tr_noop},
        {"UnityEngine.Graphics::Internal_DrawMeshNow2_Injected", tr_noop},
        {"UnityEngine.Texture::set_filterMode", rt_noop},
        {"UnityEngine.Texture::set_filterMode_Injected", rt_noop},
        {"UnityEngine.Texture::get_filterMode", cam_zero_i32},
        {"UnityEngine.Texture::get_filterMode_Injected", cam_zero_i32},
        {"UnityEngine.Texture::set_wrapMode", rt_noop},
        {"UnityEngine.Texture::set_wrapMode_Injected", rt_noop},
        {"UnityEngine.Texture::get_wrapMode", cam_zero_i32},
        {"UnityEngine.Texture::get_wrapMode_Injected", cam_zero_i32},
        {"UnityEngine.Texture::get_currentTextureMemory", zero_u64},
        {"UnityEngine.Texture::get_wrapModeU_Injected", cam_zero_i32},
        {"UnityEngine.Texture::get_wrapModeV_Injected", cam_zero_i32},
        {"UnityEngine.Texture::get_wrapModeW_Injected", cam_zero_i32},
        {"UnityEngine.Texture::set_wrapModeU_Injected", rt_noop},
        {"UnityEngine.Texture::set_wrapModeV_Injected", rt_noop},
        {"UnityEngine.Texture::set_wrapModeW_Injected", rt_noop},
        {"UnityEngine.Texture::set_anisoLevel_Injected", rt_noop},
        {"UnityEngine.Texture::set_mipMapBias_Injected", rt_noop},
        {"UnityEngine.Texture::get_mipMapBias_Injected", shader_zero_f32},
        {"UnityEngine.Texture::get_width", rt_get_width},
        {"UnityEngine.Texture::get_width_Injected", rt_get_width},
        {"UnityEngine.Texture::get_height", rt_get_height},
        {"UnityEngine.Texture::get_height_Injected", rt_get_height},
        {"UnityEngine.Texture::GetDataWidth", rt_get_width},
        {"UnityEngine.Texture::GetDataWidth_Injected", rt_get_width},
        {"UnityEngine.Texture::GetDataHeight", rt_get_height},
        {"UnityEngine.Texture::GetDataHeight_Injected", rt_get_height},
        {"UnityEngine.Texture2D::GetWritableImageData", tex2d_get_writable_image_data},
        {"UnityEngine.Texture2D::GetRawImageDataSize", tex2d_get_raw_image_data_size},
        {"UnityEngine.Texture2D::IsReadable", rt_true},
        {"UnityEngine.Texture2D::ReadPixelsImpl_Injected", tr_noop},
        {"UnityEngine.Texture2D::ResizeWithFormatImpl", tex2d_resize_impl},
        {"UnityEngine.Texture2D::Internal_CreateImpl", tex2d_internal_create},
        {"UnityEngine.Texture2D::SetAllPixels32", tex2d_set_all_pixels32},
        {"UnityEngine.Texture2D::ApplyImpl", tex2d_apply},
        {"UnityEngine.ImageConversion::LoadImage", image_conversion_load_image},
        {"UnityEngine.Texture2D::get_whiteTexture", tex2d_builtin_obj},
        {"UnityEngine.Texture2D::get_whiteTexture_Injected", tex2d_builtin},
        {"UnityEngine.Texture2D::get_blackTexture_Injected", tex2d_builtin},
        {"UnityEngine.Texture2D::get_normalTexture_Injected", tex2d_builtin},
        {"UnityEngine.Texture2D::get_linearGrayTexture_Injected", tex2d_builtin},
        {"UnityEngine.Texture2D::get_grayTexture_Injected", tex2d_builtin},
        {"UnityEngine.DebugLogHandler::Internal_Log_Injected", debug_internal_log},
        {"UnityEngine.DebugLogHandler::Internal_LogException", debug_internal_log_exception},
        {"UnityEngine.DebugLogHandler::Internal_LogException_Injected",
         debug_internal_log_exception},
        {"UnityEngine.Debug::get_isDebugBuild", app_get_is_editor},
        {"UnityEngine.Awaitable::WireupNextFrameAndEndOfFrameCallbacks", awaitable_wireup},
        {"UnityEngine.Rendering.GraphicsSettings::get_INTERNAL_currentRenderPipeline",
         graphics_current_rp},
        {"UnityEngine.Rendering.GraphicsSettings::get_INTERNAL_defaultRenderPipeline",
         graphics_current_rp},
        {"UnityEngine.Rendering.GraphicsSettings::Internal_GetSettingsForRenderPipeline_Injected",
         graphics_global_settings},
        {"UnityEngine.Rendering.GraphicsSettings::HasShaderDefine", app_get_is_editor},
        {"UnityEngine.Rendering.GraphicsSettings::set_lightsUseLinearIntensity", tr_noop},
        {"UnityEngine.Rendering.GraphicsSettings::set_useScriptableRenderPipelineBatching",
         tr_noop},
        {"UnityEngine.Rendering.GraphicsSettings::get_useScriptableRenderPipelineBatching",
         app_get_is_editor},
        {"UnityEngine.RenderAs2DUtil::InitializeCanRenderAs2D", tr_noop},
        {"UnityEngine.RenderAs2DUtil::DisposeCanRenderAs2D", tr_noop},
        {"UnityEngine.Shader::Find", shader_find},
        {"UnityEngine.Shader::TagToID", shader_name_to_id},
        {"UnityEngine.Shader::TagToID_Injected", shader_name_to_id},
        {"UnityEngine.Shader::PropertyToID", shader_name_to_id},
        {"UnityEngine.Shader::PropertyToID_Injected", shader_name_to_id},
        {"UnityEngine.Shader::EnableKeyword_Injected", tr_noop},
        {"UnityEngine.Shader::DisableKeyword_Injected", tr_noop},
        {"UnityEngine.Shader::SetGlobalFloatImpl", tr_noop},
        {"UnityEngine.Shader::SetGlobalIntImpl", tr_noop},
        {"UnityEngine.Shader::SetGlobalVectorImpl_Injected", tr_noop},
        {"UnityEngine.Shader::SetGlobalColorImpl_Injected", tr_noop},
        {"UnityEngine.Shader::SetGlobalMatrixImpl_Injected", tr_noop},
        {"UnityEngine.Shader::SetGlobalTextureImpl_Injected", tr_noop},
        {"UnityEngine.Shader::GetGlobalFloatImpl", shader_zero_f32},
        {"UnityEngine.Shader::GetGlobalIntImpl", cam_zero_i32},
        {"UnityEngine.Shader::get_isSupported_Injected", rt_true},
        {"UnityEngine.Shader::get_passCount_Injected", rt_true},
        {"UnityEngine.Shader::GetPropertyCount_Injected", cam_zero_i32},
        {"UnityEngine.MaterialPropertyBlock::CreateImpl", mpb_create_impl},
        {"UnityEngine.MaterialPropertyBlock::DestroyImpl", mpb_destroy_impl},
        {"UnityEngine.MaterialPropertyBlock::Clear_Injected", mpb_clear},
        {"UnityEngine.MaterialPropertyBlock::SetFloatImpl_Injected", mpb_set_float},
        {"UnityEngine.MaterialPropertyBlock::SetIntImpl_Injected", mpb_set_int},
        {"UnityEngine.MaterialPropertyBlock::SetVectorImpl_Injected", mpb_set_color},
        {"UnityEngine.MaterialPropertyBlock::SetColorImpl_Injected", mpb_set_color},
        {"UnityEngine.MaterialPropertyBlock::SetMatrixImpl_Injected", tr_noop},
        {"UnityEngine.MaterialPropertyBlock::SetTextureImpl_Injected", mpb_set_texture},
        {"UnityEngine.Material::CreateWithShader", mat_create},
        {"UnityEngine.Material::CreateWithShader_Injected", mat_create},
        {"UnityEngine.Material::CreateWithMaterial", mat_create},
        {"UnityEngine.Material::CreateWithMaterial_Injected", mat_create},
        {"UnityEngine.Material::CreateWithString", mat_create},
        {"UnityEngine.Material::CreateWithString_Injected", mat_create},
        {"UnityEngine.Material::SetFloatImpl_Injected", mat_set_float},
        {"UnityEngine.Material::SetIntImpl_Injected", mat_set_int},
        {"UnityEngine.Material::SetVectorImpl_Injected", mat_set_color},
        {"UnityEngine.Material::SetColorImpl_Injected", mat_set_color},
        {"UnityEngine.Material::SetMatrixImpl_Injected", tr_noop},
        {"UnityEngine.Material::SetTextureImpl", mat_set_texture},
        {"UnityEngine.Material::SetTextureImpl_Injected", mat_set_texture},
        {"UnityEngine.Material::SetTextureOffsetImpl", mat_set_offset},
        {"UnityEngine.Material::SetTextureOffsetImpl_Injected", mat_set_offset},
        {"UnityEngine.Material::SetTextureScaleImpl", mat_set_scale},
        {"UnityEngine.Material::SetTextureScaleImpl_Injected", mat_set_scale},
        {"UnityEngine.Material::GetTextureOffsetImpl", mat_get_offset},
        {"UnityEngine.Material::GetTextureOffsetImpl_Injected", mat_get_offset},
        {"UnityEngine.Material::GetTextureScaleImpl", mat_get_scale},
        {"UnityEngine.Material::GetTextureScaleImpl_Injected", mat_get_scale},
        {"UnityEngine.Material::GetColorImpl_Injected", mat_get_color},
        {"UnityEngine.Material::GetVectorImpl_Injected", mat_get_color},
        {"UnityEngine.Material::GetFloatImpl_Injected", mat_get_float},
        {"UnityEngine.Material::GetIntImpl_Injected", mat_get_int},
        {"UnityEngine.Material::GetTextureImpl", mat_get_texture_obj},
        {"UnityEngine.Material::GetTextureImpl_Injected", mat_get_texture},
        {"UnityEngine.Material::GetFirstPropertyNameIdByAttribute_Injected", mat_minus_one_i32},
        {"UnityEngine.Material::EnableKeyword_Injected", tr_noop},
        {"UnityEngine.Material::DisableKeyword_Injected", tr_noop},
        {"UnityEngine.Material::IsKeywordEnabled_Injected", app_get_is_editor},
        {"UnityEngine.Material::get_shaderKeywords", mat_get_keywords},
        {"UnityEngine.Material::set_shaderKeywords", tr_noop},
        {"UnityEngine.Material::GetShaderKeywords", mat_get_keywords},
        {"UnityEngine.Material::GetShaderKeywords_Injected", mat_get_keywords},
        {"UnityEngine.Material::SetShaderKeywords", tr_noop},
        {"UnityEngine.Material::SetShaderKeywords_Injected", tr_noop},
        {"UnityEngine.Material::set_renderQueue_Injected", tr_noop},
        {"UnityEngine.Material::get_renderQueue_Injected", cam_zero_i32},
        {"UnityEngine.Material::set_shader_Injected", tr_noop},
        {"UnityEngine.Material::HasPropertyImpl_Injected", mat_has_property},
        {"UnityEngine.Material::HasPropertyImpl", mat_has_property},
        {"UnityEngine.Material::HasProperty", mat_has_property},
        {"UnityEngine.Material::HasProperty_Injected", mat_has_property},
        {"UnityEngine.Object::FindObjectsByType", obj_find_objects},
        {"UnityEngine.Object::FindObjectsByType_Injected", obj_find_objects},
        {"UnityEngine.Object::FindObjectsOfType", obj_find_objects},
        {"UnityEngine.Object::FindObjectsOfTypeAll", obj_find_objects},
        {"UnityEngine.Material::SetPass_Injected", rt_true},
        {"UnityEngine.Material::CopyPropertiesFromMaterial_Injected", tr_noop},
        {"UnityEngine.Material::CopyMatchingPropertiesFromMaterial_Injected", tr_noop},
        {"UnityEngine.Material::ComputeCRC", mat_compute_crc},
        {"UnityEngine.Material::ComputeCRC_Injected", mat_compute_crc},
        {"UnityEngine.Application::get_platform", app_get_platform},
        {"UnityEngine.Application::get_systemLanguage", app_get_system_language},
        {"UnityEngine.Application::get_isPlaying", app_get_is_playing},
        {"UnityEngine.Application::get_isFocused", app_get_is_playing},
        {"UnityEngine.Application::get_isEditor", app_get_is_editor},
        {"UnityEngine.Application::get_isBatchMode", app_get_is_editor},
        {"UnityEngine.Application::get_runInBackground", app_get_is_playing},
        {"UnityEngine.Application::set_runInBackground", tr_noop},
        {"UnityEngine.Application::Quit", app_quit_noop},
        {"UnityEngine.Application::get_targetFrameRate", app_get_target_fps},
        {"UnityEngine.Application::set_targetFrameRate", tr_noop},
        {"UnityEngine.Application::get_dataPath", app_get_data_path_str},
        {"UnityEngine.Application::get_dataPath_Injected", app_get_data_path},
        {"UnityEngine.Application::get_streamingAssetsPath", app_get_streaming_path_str},
        {"UnityEngine.Application::get_streamingAssetsPath_Injected", app_get_streaming_path},
        {"UnityEngine.Application::get_persistentDataPath", app_get_persistent_path_str},
        {"UnityEngine.Application::get_persistentDataPath_Injected", app_get_persistent_path},
        {"UnityEngine.Application::get_temporaryCachePath", app_get_temp_path_str},
        {"UnityEngine.Application::get_temporaryCachePath_Injected", app_get_temp_path},
        {"UnityEngine.Bindings.BindingsAllocator::Free", bindings_free},
        {"UnityEngine.Audio.AudioMixer::FindMatchingGroups_Injected", mixer_find_groups},
        {"UnityEngine.Audio.AudioMixer::SetFloat_Injected", rt_true},
        {"UnityEngine.Audio.AudioMixer::GetFloat_Injected", rt_true},
        {"UnityEngine.Audio.AudioMixer::ClearFloat_Injected", rt_true},
        // UnityEngine.Video.VideoPlayer (public Unity API; graceful no-decoder stub so
        // Prepare/Play coroutines finish without throwing NotSupportedException or hanging).
        {"UnityEngine.Video.VideoPlayer::set_playOnAwake_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::get_playOnAwake_Injected", rt_false},
        {"UnityEngine.Video.VideoPlayer::set_isLooping_Injected", vp_set_loop},
        {"UnityEngine.Video.VideoPlayer::get_isLooping_Injected", vp_get_loop},
        {"UnityEngine.Video.VideoPlayer::set_skipOnDrop_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::get_skipOnDrop_Injected", rt_false},
        {"UnityEngine.Video.VideoPlayer::set_renderMode_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::get_renderMode_Injected", zero_i32},
        {"UnityEngine.Video.VideoPlayer::set_aspectRatio_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::get_aspectRatio_Injected", zero_i32},
        {"UnityEngine.Video.VideoPlayer::set_audioOutputMode_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::get_audioOutputMode_Injected", zero_i32},
        {"UnityEngine.Video.VideoPlayer::set_source_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::get_source_Injected", zero_i32},
        {"UnityEngine.Video.VideoPlayer::set_waitForFirstFrame_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::get_waitForFirstFrame_Injected", rt_false},
        {"UnityEngine.Video.VideoPlayer::set_targetTexture_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::get_targetTexture_Injected", null_ptr},
        {"UnityEngine.Video.VideoPlayer::set_targetCamera_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::get_targetCamera_Injected", null_ptr},
        {"UnityEngine.Video.VideoPlayer::set_targetCameraAlpha_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::get_targetCameraAlpha_Injected", one_f32},
        {"UnityEngine.Video.VideoPlayer::set_targetMaterialRenderer_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::set_targetMaterialProperty_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::set_clip", vp_set_clip},
        {"UnityEngine.Video.VideoPlayer::set_clip_Injected", vp_set_clip},
        {"UnityEngine.Video.VideoPlayer::get_clip", vp_get_clip_obj},
        {"UnityEngine.Video.VideoPlayer::get_clip_Injected", vp_get_clip_ptr},
        {"UnityEngine.Video.VideoPlayer::set_url_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::set_playbackSpeed_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::get_playbackSpeed_Injected", one_f32},
        {"UnityEngine.Video.VideoPlayer::set_time_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::get_time_Injected", vp_get_time},
        {"UnityEngine.Video.VideoPlayer::set_frame_Injected", tr_noop},
        {"UnityEngine.Video.VideoClip::get_length", vp_get_length},
        {"UnityEngine.Video.VideoClip::get_frameCount", zero_u64},
        {"UnityEngine.Video.VideoClip::get_frameRate", zero_f32},
        {"UnityEngine.Video.VideoClip::get_width", zero_i32},
        {"UnityEngine.Video.VideoClip::get_height", zero_i32},
        {"UnityEngine.Video.VideoClip::get_audioTrackCount", zero_i32},
        {"UnityEngine.Video.VideoPlayer::set_isLooping", vp_set_loop},
        {"UnityEngine.Video.VideoPlayer::get_isLooping", vp_get_loop},
        {"UnityEngine.Video.VideoPlayer::set_time", tr_noop},
        {"UnityEngine.Video.VideoPlayer::get_time", vp_get_time},
        {"UnityEngine.Video.VideoPlayer::get_length", vp_get_length},
        {"UnityEngine.Video.VideoPlayer::get_frameCount", zero_u64},
        {"UnityEngine.Video.VideoPlayer::get_frameRate", zero_f32},
        {"UnityEngine.Video.VideoPlayer::get_width", zero_i32},
        {"UnityEngine.Video.VideoPlayer::get_height", zero_i32},
        {"UnityEngine.Video.VideoPlayer::get_isPrepared", rt_true},
        {"UnityEngine.Video.VideoPlayer::get_isPlaying", vp_get_playing},
        {"UnityEngine.Video.VideoPlayer::get_isPaused", vp_get_paused},
        {"UnityEngine.Video.VideoPlayer::Stop", vp_stop},
        {"UnityEngine.Video.VideoPlayer::Prepare", vp_prepare},
        {"UnityEngine.Video.VideoPlayer::Pause", vp_pause},
        {"UnityEngine.Video.VideoPlayer::Play", vp_play},
        {"UnityEngine.Video.VideoPlayer::get_frame_Injected", zero_i64},
        {"UnityEngine.Video.VideoPlayer::get_length_Injected", zero_f64},
        {"UnityEngine.Video.VideoPlayer::get_frameCount_Injected", zero_u64},
        {"UnityEngine.Video.VideoPlayer::get_frameRate_Injected", zero_f32},
        {"UnityEngine.Video.VideoPlayer::get_width_Injected", zero_i32},
        {"UnityEngine.Video.VideoPlayer::get_height_Injected", zero_i32},
        {"UnityEngine.Video.VideoPlayer::get_isPrepared_Injected", rt_true},
        {"UnityEngine.Video.VideoPlayer::get_isPlaying_Injected", vp_get_playing},
        {"UnityEngine.Video.VideoPlayer::get_isPaused_Injected", vp_get_paused},
        {"UnityEngine.Video.VideoPlayer::get_canSetDirectAudioVolume_Injected", rt_false},
        {"UnityEngine.Video.VideoPlayer::get_canSetSkipOnDrop_Injected", rt_false},
        {"UnityEngine.Video.VideoPlayer::get_canSetTime_Injected", rt_false},
        {"UnityEngine.Video.VideoPlayer::get_canSetPlaybackSpeed_Injected", rt_false},
        {"UnityEngine.Video.VideoPlayer::get_canStep_Injected", rt_false},
        {"UnityEngine.Video.VideoPlayer::get_audioTrackCount_Injected", zero_i32},
        {"UnityEngine.Video.VideoPlayer::set_controlledAudioTrackCount_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::get_controlledAudioTrackCount_Injected", zero_i32},
        {"UnityEngine.Video.VideoPlayer::set_sendFrameReadyEvents_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::get_sendFrameReadyEvents_Injected", rt_false},
        {"UnityEngine.Video.VideoPlayer::set_timeReference_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::set_timeUpdateMode_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::set_externalReferenceTime_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::get_externalReferenceTime_Injected", zero_f64},
        {"UnityEngine.Video.VideoPlayer::Stop_Injected", vp_stop},
        {"UnityEngine.Video.VideoPlayer::Prepare_Injected", vp_prepare},
        {"UnityEngine.Video.VideoPlayer::Pause_Injected", vp_pause},
        {"UnityEngine.Video.VideoPlayer::Play_Injected", vp_play},
        {"UnityEngine.Video.VideoPlayer::StepForward_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::SetTargetAudioSource_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::GetTargetAudioSource_Injected", null_ptr},
        {"UnityEngine.Video.VideoPlayer::SetDirectAudioVolume", tr_noop},
        {"UnityEngine.Video.VideoPlayer::SetDirectAudioVolume_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::GetDirectAudioVolume", zero_f32},
        {"UnityEngine.Video.VideoPlayer::GetDirectAudioVolume_Injected", zero_f32},
        {"UnityEngine.Video.VideoPlayer::SetDirectAudioMute", tr_noop},
        {"UnityEngine.Video.VideoPlayer::SetDirectAudioMute_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::GetDirectAudioMute", rt_false},
        {"UnityEngine.Video.VideoPlayer::GetDirectAudioMute_Injected", rt_false},
        {"UnityEngine.Video.VideoPlayer::EnableAudioTrack", tr_noop},
        {"UnityEngine.Video.VideoPlayer::EnableAudioTrack_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::IsAudioTrackEnabled", rt_false},
        {"UnityEngine.Video.VideoPlayer::IsAudioTrackEnabled_Injected", rt_false},
        {"UnityEngine.AudioSource::set_playOnAwake_Injected", tr_noop},
        {"UnityEngine.AudioSource::set_loop", audio_set_loop},
        {"UnityEngine.AudioSource::set_loop_Injected", audio_set_loop},
        {"UnityEngine.AudioSource::get_loop", audio_get_loop},
        {"UnityEngine.AudioSource::get_loop_Injected", audio_get_loop},
        {"UnityEngine.AudioSource::set_volume", audio_set_volume},
        {"UnityEngine.AudioSource::set_volume_Injected", audio_set_volume},
        {"UnityEngine.AudioSource::get_volume", audio_get_volume},
        {"UnityEngine.AudioSource::get_volume_Injected", audio_get_volume},
        {"UnityEngine.AudioSource::set_pitch", audio_set_pitch},
        {"UnityEngine.AudioSource::set_pitch_Injected", audio_set_pitch},
        {"UnityEngine.AudioSource::SetPitch_Injected", audio_set_pitch},
        {"UnityEngine.AudioSource::GetPitch_Injected", audio_get_pitch},
        {"UnityEngine.AudioSource::set_time", audio_set_time},
        {"UnityEngine.AudioSource::set_time_Injected", audio_set_time},
        {"UnityEngine.AudioSource::get_time", audio_get_time},
        {"UnityEngine.AudioSource::get_time_Injected", audio_get_time},
        {"UnityEngine.AudioSource::set_panStereo", tr_noop},
        {"UnityEngine.AudioSource::get_panStereo", shader_zero_f32},
        {"UnityEngine.AudioSource::set_spatialBlend_Injected", tr_noop},
        {"UnityEngine.AudioSource::set_outputAudioMixerGroup_Injected", tr_noop},
        {"UnityEngine.AudioSource::set_clip", audio_set_clip},
        {"UnityEngine.AudioSource::set_clip_Injected", audio_set_clip},
        {"UnityEngine.AudioSource::set_generatorObject_Injected", audio_set_clip},
        {"UnityEngine.AudioSource::get_clip", audio_get_clip_obj},
        {"UnityEngine.AudioSource::get_generatorObject_Injected", audio_get_clip},
        {"UnityEngine.AudioSource::set_mute", audio_set_mute},
        {"UnityEngine.AudioSource::set_mute_Injected", audio_set_mute},
        {"UnityEngine.AudioSource::get_mute", audio_get_mute},
        {"UnityEngine.AudioSource::get_mute_Injected", audio_get_mute},
        {"UnityEngine.AudioSource::set_bypassEffects_Injected", tr_noop},
        {"UnityEngine.AudioSource::set_bypassListenerEffects_Injected", tr_noop},
        {"UnityEngine.AudioSource::set_bypassReverbZones_Injected", tr_noop},
        {"UnityEngine.AudioSource::Stop", audio_stop},
        {"UnityEngine.AudioSource::Stop_Injected", audio_stop},
        {"UnityEngine.AudioSource::Play", audio_play},
        {"UnityEngine.AudioSource::Play_Injected", audio_play},
        {"UnityEngine.AudioSource::PlayHelper", audio_play},
        {"UnityEngine.AudioSource::PlayHelper_Injected", audio_play},
        {"UnityEngine.AudioSource::PlayOneShotHelper", audio_play_one_shot},
        {"UnityEngine.AudioSource::PlayOneShotHelper_Injected", audio_play_one_shot},
        {"UnityEngine.AudioSource::Pause", audio_pause},
        {"UnityEngine.AudioSource::INTERNAL_CALL_Pause", audio_pause},
        {"UnityEngine.AudioSource::Pause_Injected", audio_pause},
        {"UnityEngine.AudioSource::UnPause", audio_unpause},
        {"UnityEngine.AudioSource::INTERNAL_CALL_UnPause", audio_unpause},
        {"UnityEngine.AudioSource::UnPause_Injected", audio_unpause},
        {"UnityEngine.AudioSource::get_isPlaying", audio_get_is_playing},
        {"UnityEngine.AudioSource::get_isPlaying_Injected", audio_get_is_playing},
        {"UnityEngine.AudioClip::Construct_Internal", clip_construct_internal},
        {"UnityEngine.AudioClip::Init_Internal", clip_create_user_sound},
        {"UnityEngine.AudioClip::CreateUserSound", clip_create_user_sound},
        {"UnityEngine.AudioClip::SetData", rt_true},
        {"UnityEngine.AudioClip::GetData", rt_true},
        {"UnityEngine.AudioClip::GetName", obj_get_name_str},
        {"UnityEngine.AudioClip::GetName_Injected", obj_get_name},
        {"UnityEngine.AudioClip::get_length", clip_get_length},
        {"UnityEngine.AudioClip::get_length_Injected", clip_get_length},
        {"UnityEngine.AudioClip::get_samples", clip_get_samples},
        {"UnityEngine.AudioClip::get_samples_Injected", clip_get_samples},
        {"UnityEngine.AudioClip::get_channels", clip_get_channels},
        {"UnityEngine.AudioClip::get_channels_Injected", clip_get_channels},
        {"UnityEngine.AudioClip::get_frequency", clip_get_frequency},
        {"UnityEngine.AudioClip::get_frequency_Injected", clip_get_frequency},
        {"UnityEngine.AudioClip::get_isReadyToPlay", rt_true},
        {"UnityEngine.AudioClip::get_isReadyToPlay_Injected", rt_true},
        {"UnityEngine.AudioClip::get_loadState", clip_load_state},
        {"UnityEngine.AudioClip::get_loadState_Injected", clip_load_state},
        {"UnityEngine.AudioClip::LoadAudioData", rt_true},
        {"UnityEngine.AudioClip::LoadAudioData_Injected", rt_true},
        {"UnityEngine.AudioClip::UnloadAudioData", rt_true},
        {"UnityEngine.AudioClip::UnloadAudioData_Injected", rt_true},
        {"UnityEngine.TextAsset::get_bytes_Injected", text_get_bytes},
        {"UnityEngine.TextAsset::GetDataPtr_Injected", text_data_ptr},
        {"UnityEngine.TextAsset::GetDataSize_Injected", text_data_size},
        {"UnityEngine.Resources::Load", resources_load},
        {"UnityEngine.ResourcesAPIInternal::Load", resources_load},
        {"UnityEngine.ResourcesAPIInternal::LoadAsyncInternal_Injected",
         resources_load_async_inj},
        {"UnityEngine.ResourcesAPIInternal::FindShaderByName_Injected", resources_find_shader},
        {"UnityEngine.AnimationCurve::Internal_Create_Injected", anim_curve_create},
        {"UnityEngine.AnimationCurve::Internal_Destroy", anim_curve_destroy},
        {"UnityEngine.AnimationCurve::Evaluate_Injected", anim_curve_eval},
        {"UnityEngine.AnimationCurve::AddKey_Injected", anim_curve_add_key_fv},
        {"UnityEngine.AnimationCurve::AddKey_Internal_Injected", anim_curve_add_key_kf},
        {"UnityEngine.AnimationCurve::get_length_Injected", anim_curve_len},
        {"UnityEngine.AnimationCurve::GetKey_Injected", anim_curve_get_key},
        {"UnityEngine.AnimationCurve::MoveKey_Injected", anim_curve_move_key},
        {"UnityEngine.AnimationCurve::RemoveKey_Injected", anim_curve_remove_key},
        {"UnityEngine.AnimationCurve::ClearKeys_Injected", anim_curve_clear_keys},
        {"UnityEngine.AnimationCurve::get_keys_Injected", anim_curve_get_keys},
        {"UnityEngine.AnimationCurve::set_keys_Injected", anim_curve_set_keys_span},
        {"UnityEngine.AnimationCurve::SmoothTangents_Injected", tr_noop},
        {"UnityEngine.AnimationCurve::SmoothTangents", tr_noop},
        {"UnityEngine.AnimationCurve::SetKeys_Injected", anim_curve_set_keys_span},
        {"UnityEngine.AnimationCurve::SetKeysWithSpan_Injected", anim_curve_set_keys_span},
        {"UnityEngine.AnimationCurve::set_postWrapMode_Injected", anim_curve_set_post_wrap},
        {"UnityEngine.AnimationCurve::set_preWrapMode_Injected", anim_curve_set_pre_wrap},
        {"UnityEngine.AnimationCurve::get_postWrapMode_Injected", anim_curve_get_post_wrap},
        {"UnityEngine.AnimationCurve::get_preWrapMode_Injected", anim_curve_get_pre_wrap},
        {"UnityEngine.Time::get_fixedDeltaTime", time_fixed_delta},
        {"UnityEngine.LowLevel.PlayerLoop::GetCurrentPlayerLoopInternal", player_loop_get_current},
        {"UnityEngine.LowLevel.PlayerLoop::GetDefaultPlayerLoopInternal", player_loop_get_current},
        {"UnityEngine.LowLevel.PlayerLoop::SetPlayerLoopInternal", player_loop_set_current},
        {"UnityEngine.Animator::StringToHash", anim_string_to_hash},
        {"UnityEngine.Animator::StringToHash_Injected", anim_string_to_hash},
        {"UnityEngine.Animator::get_runtimeAnimatorController", anim_get_controller},
        {"UnityEngine.Animator::get_runtimeAnimatorController_Injected", anim_get_controller},
        {"UnityEngine.Animator::GetBehaviours", anim_get_behaviours},
        {"UnityEngine.Animator::GetBehaviours_Injected", anim_get_behaviours},
        {"UnityEngine.Animator::get_layerCount", anim_get_layer_count},
        {"UnityEngine.Animator::get_layerCount_Injected", anim_get_layer_count},
        {"UnityEngine.Animator::GetLayerWeight", anim_get_layer_weight},
        {"UnityEngine.Animator::GetLayerWeight_Injected", anim_get_layer_weight},
        {"UnityEngine.Animator::GetCurrentAnimatorClipInfo", anim_get_clip_info},
        {"UnityEngine.Animator::GetCurrentAnimatorClipInfo_Injected", anim_get_clip_info},
        {"UnityEngine.Animator::GetNextAnimatorClipInfo", anim_get_clip_info},
        {"UnityEngine.Animator::GetNextAnimatorClipInfo_Injected", anim_get_clip_info},
        {"UnityEngine.Animator::GetAnimatorStateInfo", anim_get_state_info},
        {"UnityEngine.Animator::GetAnimatorStateInfo_Injected", anim_get_state_info},
        {"UnityEngine.Animator::GetCurrentAnimatorStateInfo", anim_get_state_info_ret},
        {"UnityEngine.Animator::GetCurrentAnimatorStateInfo_Injected", anim_get_state_info_ret},
        {"UnityEngine.Animator::GetNextAnimatorStateInfo", anim_get_state_info_ret},
        {"UnityEngine.Animator::GetNextAnimatorStateInfo_Injected", anim_get_state_info_ret},
        {"UnityEngine.Animations.AnimatorControllerPlayable::GetCurrentAnimatorClipInfoInternal",
         anim_get_clip_info},
        {"UnityEngine.Animations.AnimatorControllerPlayable::GetNextAnimatorClipInfoInternal",
         anim_get_clip_info},
        {"UnityEngine.Animations.AnimatorControllerPlayable::GetAnimatorClipInfoInternal",
         anim_get_clip_info},
        {"UnityEngine.Animator::HasState", rt_true},
        {"UnityEngine.Animator::HasState_Injected", rt_true},
        {"UnityEngine.Animator::IsInTransition", rt_false},
        {"UnityEngine.Animator::IsInTransition_Injected", rt_false},
        {"UnityEngine.Animator::Play", tr_noop},
        {"UnityEngine.Animator::Play_Injected", tr_noop},
        {"UnityEngine.Animator::CrossFadeInFixedTime", tr_noop},
        {"UnityEngine.Animator::CrossFadeInFixedTime_Injected", tr_noop},
        {"UnityEngine.AnimatorClipInfo::InstanceIDToAnimationClipPPtr", anim_clip_info_resolve},
        {"UnityEngine.AnimatorClipInfo::InstanceIDToAnimationClipPPtr_Injected",
         anim_clip_info_resolve},
        {"UnityEngine.Motion::get_isLooping", motion_is_looping},
        {"UnityEngine.Motion::get_isLooping_Injected", motion_is_looping},
        {"UnityEngine.Audio.AudioMixerGroup::get_audioMixer", canvas_null_ptr},
        {"UnityEngine.Audio.AudioMixerGroup::get_audioMixer_Injected", canvas_null_ptr},
        {"UnityEngine.Audio.AudioMixer::SetFloat", app_get_is_editor},
        {"UnityEngine.Audio.AudioMixer::SetFloat_Injected", app_get_is_editor},
        {"UnityEngine.Audio.AudioMixer::GetFloat", app_get_is_editor},
        {"UnityEngine.Audio.AudioMixer::GetFloat_Injected", app_get_is_editor},
        {"UnityEngine.Audio.AudioMixer::ClearFloat", app_get_is_editor},
        {"UnityEngine.Audio.AudioMixer::ClearFloat_Injected", app_get_is_editor},
        {"UnityEngine.Mesh::Internal_Create", mesh_internal_create},
        {"UnityEngine.Mesh::ClearImpl", mesh_clear},
        {"UnityEngine.Mesh::ClearImpl_Injected", mesh_clear},
        {"UnityEngine.Mesh::MarkDynamicImpl", tr_noop},
        {"UnityEngine.Mesh::MarkDynamicImpl_Injected", tr_noop},
        {"UnityEngine.Mesh::SetArrayForChannelImpl", mesh_set_channel},
        {"UnityEngine.Mesh::SetArrayForChannelImpl_Injected", mesh_set_channel},
        {"UnityEngine.Mesh::SetSizedArrayForChannelImpl", mesh_set_channel},
        {"UnityEngine.Mesh::SetSizedArrayForChannelImpl_Injected", mesh_set_channel},
        {"UnityEngine.Mesh::SetIndicesImpl", mesh_set_indices},
        {"UnityEngine.Mesh::SetIndicesImpl_Injected", mesh_set_indices},
        {"Unity.Jobs.LowLevel.Unsafe.JobsUtility::CreateJobReflectionData",
         jobs_create_refl_data},
        {"Unity.Jobs.LowLevel.Unsafe.JobsUtility::Schedule_Injected", jobs_schedule_inj},
        {"Unity.Jobs.JobHandle::ScheduleBatchedJobs", jobs_complete_noop},
        {"Unity.Jobs.JobHandle::ScheduleBatchedJobsAndComplete", jobs_complete_noop},
        {"UnityEngine.Mesh::RecalculateBoundsImpl", tr_noop},
        {"UnityEngine.Mesh::RecalculateBoundsImpl_Injected", tr_noop},
        {"UnityEngine.Mesh::SetSubMeshCount", tr_noop},
        {"UnityEngine.Mesh::SetSubMeshCount_Injected", tr_noop},
        {"UnityEngine.Mesh::get_subMeshCount", mesh_one_i32},
        {"UnityEngine.Mesh::get_subMeshCount_Injected", mesh_one_i32},
        {"UnityEngine.Mesh::set_subMeshCount", tr_noop},
        {"UnityEngine.Mesh::set_subMeshCount_Injected", tr_noop},
        {"UnityEngine.Mesh::SetSubMesh_Injected", tr_noop},
        {"UnityEngine.Mesh::RecalculateBoundsImpl_Injected", tr_noop},
        {"UnityEngine.Mesh::set_bounds_Injected", tr_noop},
        {"UnityEngine.Mesh::get_bounds_Injected", tr_noop},
        {"UnityEngine.Mesh::get_vertexCount_Injected", mesh_get_vcount},
        {"UnityEngine.Mesh::get_canAccess_Injected", rt_true},
        {"UnityEngine.Mesh::get_indexFormat_Injected", cam_zero_i32},
        {"UnityEngine.Mesh::set_indexFormat_Injected", tr_noop},
        {"UnityEngine.Mesh::GetIndexCountImpl_Injected", mesh_get_icount},
        {"UnityEngine.Mesh::UploadMeshDataImpl_Injected", tr_noop},
        {"UnityEngine.Mesh::SetVertexBufferParamsFromArray_Injected", tr_noop},
        {"UnityEngine.Mesh::InternalSetVertexBufferData_Injected", tr_noop},
        {"UnityEngine.Mesh::InternalSetIndexBufferData_Injected", tr_noop},
        {"UnityEngine.Mesh::SetIndexBufferParams_Injected", tr_noop},
        {"UnityEngine.Mesh::get_canAccess", rt_true},
        {"UnityEngine.MeshFilter::set_sharedMesh", mf_set_mesh},
        {"UnityEngine.MeshFilter::set_sharedMesh_Injected", mf_set_mesh},
        {"UnityEngine.MeshFilter::get_sharedMesh", mf_get_mesh_obj},
        {"UnityEngine.MeshFilter::get_sharedMesh_Injected", mf_get_mesh},
        {"UnityEngine.MeshFilter::set_mesh", mf_set_mesh},
        {"UnityEngine.MeshFilter::set_mesh_Injected", mf_set_mesh},
        {"UnityEngine.MeshFilter::get_mesh", mf_get_mesh_obj},
        {"UnityEngine.MeshFilter::get_mesh_Injected", mf_get_mesh},
        {"UnityEngine.Renderer::set_sharedMaterial_Injected", rend_set_material},
        {"UnityEngine.Renderer::get_sharedMaterial_Injected", rend_get_material},
        {"UnityEngine.Renderer::SetMaterialArray_Injected", rend_set_material_array},
        {"UnityEngine.MonoBehaviour::InvokeDelayed", tr_noop},
        {"UnityEngine.Renderer::SetMaterial", rend_set_material},
        {"UnityEngine.Renderer::SetMaterial_Injected", rend_set_material},
        {"UnityEngine.Renderer::GetMaterial", rend_get_material_obj},
        {"UnityEngine.Renderer::GetMaterial_Injected", rend_get_material},
        {"UnityEngine.Renderer::GetSharedMaterial", rend_get_material_obj},
        {"UnityEngine.Renderer::GetSharedMaterial_Injected", rend_get_material},
        {"UnityEngine.Renderer::GetMaterialArray_Injected", rend_get_material_array},
        {"UnityEngine.Renderer::GetSharedMaterialArray_Injected", rend_get_material_array},
        {"UnityEngine.Renderer::set_allowOcclusionWhenDynamic_Injected", tr_noop},
        {"UnityEngine.Renderer::set_material_Injected", rend_set_material},
        {"UnityEngine.Renderer::get_material_Injected", rend_get_material},
        {"UnityEngine.Renderer::set_sortingOrder_Injected", rend_set_sort_order},
        {"UnityEngine.Renderer::get_sortingOrder_Injected", rend_get_sort_order},
        {"UnityEngine.Renderer::set_sortingLayerID_Injected", rend_set_sort_layer},
        {"UnityEngine.Renderer::get_sortingLayerID_Injected", rend_get_sort_layer},
        {"UnityEngine.Renderer::set_enabled_Injected", rend_set_enabled},
        {"UnityEngine.Renderer::get_enabled_Injected", rend_get_enabled},
        {"UnityEngine.SpriteRenderer::set_sprite", sr_set_sprite},
        {"UnityEngine.SpriteRenderer::set_sprite_Injected", sr_set_sprite},
        {"UnityEngine.SpriteRenderer::get_sprite", sr_get_sprite_obj},
        {"UnityEngine.SpriteRenderer::get_sprite_Injected", sr_get_sprite},
        {"UnityEngine.SpriteRenderer::set_color_Injected", sr_set_color},
        {"UnityEngine.SpriteRenderer::get_color_Injected", sr_get_color},
        {"UnityEngine.SpriteRenderer::set_flipX_Injected", sr_set_flip_x},
        {"UnityEngine.SpriteRenderer::get_flipX_Injected", sr_get_flip_x},
        {"UnityEngine.SpriteRenderer::set_flipY_Injected", sr_set_flip_y},
        {"UnityEngine.SpriteRenderer::get_flipY_Injected", sr_get_flip_y},
        {"UnityEngine.Renderer::set_forceRenderingOff_Injected", tr_noop},
        {"UnityEngine.Renderer::get_forceRenderingOff_Injected", app_get_is_editor},
        {"UnityEngine.Renderer::Internal_SetPropertyBlock_Injected", rend_set_mpb},
        {"UnityEngine.Renderer::Internal_GetPropertyBlock_Injected", rend_get_mpb},
        {"UnityEngine.Renderer::Internal_SetPropertyBlockMaterialIndex_Injected", rend_set_mpb},
        {"UnityEngine.Renderer::set_shadowCastingMode_Injected", tr_noop},
        {"UnityEngine.Renderer::set_receiveShadows_Injected", tr_noop},
        {"UnityEngine.Renderer::set_lightProbeUsage_Injected", tr_noop},
        {"UnityEngine.Renderer::set_reflectionProbeUsage_Injected", tr_noop},
        {"UnityEngine.Renderer::set_motionVectorGenerationMode_Injected", tr_noop},
        {"UnityEngine.Renderer::get_bounds_Injected", tr_noop},
        {"UnityEngine.ResourcesAPIInternal::UnloadAsset_Injected", tr_noop},
        {"UnityEngine.AssetBundle::LoadFromFile_Internal", ab_load_from_file},
        {"UnityEngine.AssetBundle::LoadFromMemory_Internal", null_obj},
        {"UnityEngine.AssetBundle::LoadAsset_Internal", ab_load_asset},
        {"UnityEngine.AssetBundle::LoadAllAssets_Internal", null_obj},
        {"UnityEngine.AssetBundle::GetAllAssetNames", ab_get_all_names},
        {"UnityEngine.AssetBundle::Unload", tr_noop},
        {"UnityEngine.RectOffset::InternalCreate", rect_offset_create},
        {"UnityEngine.RectOffset::InternalDestroy", rect_offset_destroy},
        {"UnityEngine.RectOffset::get_left_Injected", rect_offset_get_l},
        {"UnityEngine.RectOffset::set_left_Injected", rect_offset_set_l},
        {"UnityEngine.RectOffset::get_right_Injected", rect_offset_get_r},
        {"UnityEngine.RectOffset::set_right_Injected", rect_offset_set_r},
        {"UnityEngine.RectOffset::get_top_Injected", rect_offset_get_t},
        {"UnityEngine.RectOffset::set_top_Injected", rect_offset_set_t},
        {"UnityEngine.RectOffset::get_bottom_Injected", rect_offset_get_b},
        {"UnityEngine.RectOffset::set_bottom_Injected", rect_offset_set_b},
        {"UnityEngine.RectOffset::get_horizontal_Injected", rect_offset_get_h},
        {"UnityEngine.RectOffset::get_vertical_Injected", rect_offset_get_v},
        {"UnityEngine.RectOffset::Add_Injected", rect_offset_add_rem},
        {"UnityEngine.RectOffset::Remove_Injected", rect_offset_add_rem},
        {"UnityEngine.Event::Internal_Create", event_internal_create},
        {"UnityEngine.Event::Internal_Destroy", event_internal_destroy},
        {"UnityEngine.Event::CopyFromPtr_Injected", tr_noop},
        {"UnityEngine.Event::get_type_Injected", cam_zero_i32},
        {"UnityEngine.Event::GetEventCount", cam_zero_i32},
        {"UnityEngine.Event::PopEvent_Injected", app_get_is_editor},
        {"UnityEngine.Event::Internal_Use", tr_noop},
        {"UnityEngine.GUIStyle::Internal_Create", guistyle_create},
        {"UnityEngine.GUIStyle::Internal_Destroy", guistyle_destroy},
        {"UnityEngine.GUIStyle::Internal_Copy_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_rawName_Injected", guistyle_get_name},
        {"UnityEngine.GUIStyle::set_rawName_Injected", guistyle_set_name},
        {"UnityEngine.GUIStyle::get_fontSize_Injected", cam_zero_i32},
        {"UnityEngine.GUIStyle::set_fontSize_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_alignment_Injected", cam_zero_i32},
        {"UnityEngine.GUIStyle::set_alignment_Injected", tr_noop},
        {"UnityEngine.GUIStyle::set_wordWrap_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_wordWrap_Injected", app_get_is_editor},
        {"UnityEngine.GUIStyle::set_richText_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_richText_Injected", app_get_is_editor},
        {"UnityEngine.GUIStyle::set_contentOffset_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_contentOffset_Injected", tr_noop},
        {"UnityEngine.GUIStyle::set_clipOffset_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_clipOffset_Injected", tr_noop},
        {"UnityEngine.GUIStyle::set_Internal_clipOffset_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_Internal_clipOffset_Injected", tr_noop},
        {"UnityEngine.GUIStyle::set_fixedWidth_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_fixedWidth_Injected", shader_zero_f32},
        {"UnityEngine.GUIStyle::set_fixedHeight_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_fixedHeight_Injected", shader_zero_f32},
        {"UnityEngine.GUIStyle::set_stretchWidth_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_stretchWidth_Injected", app_get_is_editor},
        {"UnityEngine.GUIStyle::set_stretchHeight_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_stretchHeight_Injected", app_get_is_editor},
        {"UnityEngine.GUIStyle::set_clipping_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_clipping_Injected", cam_zero_i32},
        {"UnityEngine.GUIStyle::set_imagePosition_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_imagePosition_Injected", cam_zero_i32},
        {"UnityEngine.GUIStyle::set_fontStyle_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_fontStyle_Injected", cam_zero_i32},
        {"UnityEngine.GUIStyle::set_font_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_font_Injected", canvas_null_ptr},
        {"UnityEngine.GUIStyle::set_isGizmo_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_isGizmo_Injected", app_get_is_editor},
        {"UnityEngine.GUIStyle::Internal_GetCursorFlashOffset", shader_zero_f32},
        {"UnityEngine.GUIStyle::Internal_CalcSizeWithConstraints_Injected", tr_noop},
        {"UnityEngine.GUIStyle::Internal_CalcMinMaxWidth_Injected", tr_noop},
        {"UnityEngine.GUIStyle::Internal_GetTextRectOffset_Injected", tr_noop},
        {"UnityEngine.GUIStyle::SetDefaultFont_Injected", tr_noop},
        {"UnityEngine.GUIStyle::GetDefaultFont_Injected", canvas_null_ptr},
        {"UnityEngine.GUIStyle::GetStyleStatePtr_Injected", guistyle_get_ss_ptr},
        {"UnityEngine.GUIStyle::AssignStyleState_Injected", tr_noop},
        {"UnityEngine.GUIStyle::GetRectOffsetPtr_Injected", guistyle_get_ro_ptr},
        {"UnityEngine.GUIStyle::AssignRectOffset_Injected", tr_noop},
        {"UnityEngine.GUIStyle::Internal_Draw_Injected", tr_noop},
        {"UnityEngine.GUIStyle::Internal_Draw2_Injected", tr_noop},
        {"UnityEngine.GUIStyle::Internal_CalcSize_Injected", tr_noop},
        {"UnityEngine.GUIStyle::Internal_CalcHeight_Injected", shader_zero_f32},
        {"UnityEngine.GUIStyleState::Init", guistylestate_init},
        {"UnityEngine.GUIStyleState::Cleanup", guistylestate_cleanup},
        {"UnityEngine.GUIStyleState::set_textColor_Injected", tr_noop},
        {"UnityEngine.GUIStyleState::get_textColor_Injected", tr_noop},
        {"UnityEngine.GUIStyleState::set_background_Injected", tr_noop},
        {"UnityEngine.GUIStyleState::get_background_Injected", canvas_null_ptr},
        {"UnityEngine.ResourcesAPIInternal::FindObjectsOfTypeAll", resources_find_all},
        {"UnityEngine.JsonUtility::FromJsonInternal", json_from_internal},
        {"UnityEngine.JsonUtility::ToJsonInternal_Injected", json_to_internal},
        {"UnityEngine.ScriptableObject::CreateScriptableObjectInstanceFromType", so_create_from_type},
        {"UnityEngine.ScriptableObject::CreateScriptableObject", so_attach_native},
        {"UnityEngine.AnimationClip::Internal_CreateAnimationClip", anim_clip_create},
        {"UnityEngine.AnimationClip::Internal_CreateAnimationClip_Injected", anim_clip_create},
        {"UnityEngine.AnimationClip::set_legacy", tr_noop},
        {"UnityEngine.AnimationClip::set_legacy_Injected", tr_noop},
        {"UnityEngine.AnimationClip::get_legacy", rt_true},
        {"UnityEngine.AnimationClip::get_legacy_Injected", rt_true},
        {"UnityEngine.AnimationClip::set_wrapMode", tr_noop},
        {"UnityEngine.AnimationClip::set_wrapMode_Injected", tr_noop},
        {"UnityEngine.AnimationClip::get_wrapMode", cam_zero_i32},
        {"UnityEngine.AnimationClip::get_wrapMode_Injected", cam_zero_i32},
        {"UnityEngine.AnimationClip::get_length", anim_clip_get_length},
        {"UnityEngine.AnimationClip::get_length_Injected", anim_clip_get_length},
        {"UnityEngine.AnimationClip::GetEventsInternal", anim_clip_get_events},
        {"UnityEngine.AnimationClip::GetEventsInternal_Injected", anim_clip_get_events},
        {"UnityEngine.AnimationClip::get_events", anim_clip_get_events},
        {"UnityEngine.AnimationClip::get_events_Injected", anim_clip_get_events},
        {"UnityEngine.AnimationClip::SetCurve", tr_noop},
        {"UnityEngine.AnimationClip::SetCurve_Injected", tr_noop},
        {"UnityEngine.AnimationClip::EnsureQuaternionContinuity", tr_noop},
        {"UnityEngine.AnimationClip::EnsureQuaternionContinuity_Injected", tr_noop},
        {"UnityEngine.AnimationClip::ClearCurves", tr_noop},
        {"UnityEngine.AnimationClip::ClearCurves_Injected", tr_noop},
        {"UnityEngine.TextGenerator::Internal_Create", dummy_handle_ptr},
        {"UnityEngine.TextGenerator::get_rectExtents_Injected",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memset(argv[1].as.ptr, 0, sizeof(Rect));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Random::InitState",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*, proscenia_value_t*,
            proscenia_error_buf_t*) -> proscenia_script_status_t { return PROSCENIA_SCRIPT_OK; }},
        {"UnityEngine.Random::get_value",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*, proscenia_value_t* out_res,
            proscenia_error_buf_t*) -> proscenia_script_status_t {
             static uint32_t state = 0x6D2B79F5u;
             state ^= state << 13u;
             state ^= state >> 17u;
             state ^= state << 5u;
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_F32;
                 out_res->as.f32 = static_cast<float>(state & 0x00FFFFFFu) / 16777216.0f;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Random::Range",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             static uint32_t state = 0x9E3779B9u;
             state ^= state << 13u;
             state ^= state >> 17u;
             state ^= state << 5u;
             if (!out_res || argc < 2) return PROSCENIA_SCRIPT_OK;
             const float t = static_cast<float>(state & 0x00FFFFFFu) / 16777216.0f;
             if (argv[0].kind == PROSCENIA_VAL_F32 || argv[1].kind == PROSCENIA_VAL_F32) {
                 const float lo = (argv[0].kind == PROSCENIA_VAL_F32)
                                      ? argv[0].as.f32
                                      : static_cast<float>(argv[0].as.i32);
                 const float hi = (argv[1].kind == PROSCENIA_VAL_F32)
                                      ? argv[1].as.f32
                                      : static_cast<float>(argv[1].as.i32);
                 out_res->kind = PROSCENIA_VAL_F32;
                 out_res->as.f32 = lo + (hi - lo) * t;
             } else {
                 const int32_t lo = argv[0].as.i32;
                 const int32_t hi = argv[1].as.i32;
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = (hi > lo) ? (lo + static_cast<int32_t>(state % static_cast<uint32_t>(hi - lo))) : lo;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Random::RandomRangeInt",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             static uint32_t state = 0x85EBCA6Bu;
             state ^= state << 13u;
             state ^= state >> 17u;
             state ^= state << 5u;
             if (!out_res || argc < 2) return PROSCENIA_SCRIPT_OK;
             const int32_t lo = argv[0].as.i32;
             const int32_t hi = argv[1].as.i32;
             out_res->kind = PROSCENIA_VAL_I32;
             out_res->as.i32 =
                 (hi > lo) ? (lo + static_cast<int32_t>(state % static_cast<uint32_t>(hi - lo)))
                           : lo;
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Mathf::NextPowerOfTwo",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             int32_t res = 0;
             if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_I32 && argv[0].as.i32 > 0) {
                 uint32_t v = static_cast<uint32_t>(argv[0].as.i32) - 1u;
                 v |= v >> 1;
                 v |= v >> 2;
                 v |= v >> 4;
                 v |= v >> 8;
                 v |= v >> 16;
                 res = static_cast<int32_t>(v + 1u);
             }
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = res;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Display::RelativeMouseAtImpl", display_relative_mouse_at},
        {"UnityEngine.Input::GetAxis", shader_zero_f32},
        {"UnityEngine.Input::GetAxisRaw", shader_zero_f32},
        {"UnityEngine.Input::GetButtonDown", rt_false},
        {"UnityEngine.Input::INTERNAL_get_mouseScrollDelta", legacy_scroll_delta},
        {"UnityEngine.Input::INTERNAL_get_mousePosition", legacy_mouse_pos},
        {"UnityEngine.Input::get_mousePosition_Injected", legacy_mouse_pos},
        {"UnityEngine.Input::get_mouseScrollDelta_Injected", legacy_scroll_delta},
        {"UnityEngine.Input::GetMouseButton", legacy_mouse_btn},
        {"UnityEngine.Input::GetMouseButtonDown", legacy_mouse_btn_down},
        {"UnityEngine.Input::GetMouseButtonUp", legacy_mouse_btn_up},
        {"UnityEngine.Input::GetKeyInt", legacy_key_held},
        {"UnityEngine.Input::GetKeyDownInt", legacy_key_down},
        {"UnityEngine.Input::GetKeyUpInt", legacy_key_up},
        {"UnityEngine.Input::get_anyKey", legacy_any_key},
        {"UnityEngine.Input::get_anyKeyDown", legacy_any_key_down},
        {"UnityEngine.Input::get_compositionString_Injected", legacy_empty_span},
        {"UnityEngine.Input::get_inputString_Injected", legacy_empty_span},
        {"UnityEngine.TouchScreenKeyboard::get_isInPlaceEditingAllowed", app_get_is_editor},
        {"UnityEngine.TouchScreenKeyboard::get_isSupported", app_get_is_editor},
        {"UnityEngine.Input::get_touchCount", cam_zero_i32},
        {"UnityEngine.Input::get_mousePresent", rt_true},
        {"UnityEngine.Input::get_touchSupported", app_get_is_editor},
        {"UnityEngine.Input::get_multiTouchEnabled", app_get_is_editor},
        {"UnityEngine.Input::set_multiTouchEnabled", tr_noop},
        {"UnityEngine.Internal.InputUnsafeUtility::GetButton", app_get_is_editor},
        {"UnityEngine.Internal.InputUnsafeUtility::GetButton_Injected", app_get_is_editor},
        {"UnityEngine.Internal.InputUnsafeUtility::GetButtonDown", app_get_is_editor},
        {"UnityEngine.Internal.InputUnsafeUtility::GetButtonDown_Injected", app_get_is_editor},
        {"UnityEngine.Internal.InputUnsafeUtility::GetButtonUp", app_get_is_editor},
        {"UnityEngine.Internal.InputUnsafeUtility::GetButtonUp_Injected", app_get_is_editor},
        {"UnityEngine.Internal.InputUnsafeUtility::GetAxis", input_zero_f32},
        {"UnityEngine.Internal.InputUnsafeUtility::GetAxis_Injected", input_zero_f32},
        {"UnityEngine.Internal.InputUnsafeUtility::GetAxisRaw", input_zero_f32},
        {"UnityEngine.Internal.InputUnsafeUtility::GetAxisRaw_Injected", input_zero_f32},
    };
    for (const auto& b : bindings) {
        if (host->vtable->register_icall(host, b.sig, b.fn, this) != PROSCENIA_SCRIPT_OK) {
            return Result<void>::fail(ErrorCode::ScriptError,
                                      std::string("Failed to register icall: ") + b.sig);
        }
    }
    return Result<void>::ok();
}

} // namespace proscenia
