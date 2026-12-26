#include "proscenia/engine/unity_object_bridge.hpp"

#include "bridge_internal.hpp"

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
#include <fstream>
#include <functional>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace proscenia {

namespace bridge_detail {


// Public Unity 6000.x blittable interop struct layouts:
//  ManagedSpanWrapper:    { void* begin; int32_t length; }
//  BlittableArrayWrapper: { void* data;  int32_t size; int32_t updateFlags; }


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

std::string uwr_read_span_or_str(const proscenia_value_t& v) {
    if (v.kind == PROSCENIA_VAL_UTF8_VIEW && v.as.utf8.data) {
        return std::string(v.as.utf8.data, v.as.utf8.length);
    }
    if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) {
        const auto* span = static_cast<const ManagedSpanWrapper*>(v.as.ptr);
        if (span->begin && span->length > 0) {
            const auto* u16 = static_cast<const char16_t*>(span->begin);
            std::string out;
            out.reserve(static_cast<size_t>(span->length));
            for (int32_t i = 0; i < span->length; ++i) {
                const uint32_t ch = static_cast<uint32_t>(u16[i]);
                if (ch >= 0xD800u && ch <= 0xDBFFu && i + 1 < span->length) {
                    const uint32_t lo = static_cast<uint32_t>(u16[i + 1]);
                    if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                        append_codepoint_utf8(
                            out, 0x10000u + (((ch - 0xD800u) << 10u) | (lo - 0xDC00u)));
                        ++i;
                        continue;
                    }
                }
                append_codepoint_utf8(out, ch);
            }
            return out;
        }
    }
    return {};
}

std::optional<std::string> uwr_decode_url_path(std::string_view url) {
    std::string s(url);
    const auto q = s.find_first_of("?#");
    if (q != std::string::npos) s.resize(q);
    if (s.starts_with("file:///")) {
        s.erase(0, 7);
    } else if (s.starts_with("file://")) {
        s.erase(0, 7);
    } else if (s.find("://") != std::string::npos) {
        return std::nullopt;
    }
    std::string out;
    out.reserve(s.size());
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const int hi = hex(s[i + 1]);
            const int lo = hex(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i] == '\\' ? '/' : s[i]);
    }
    return out;
}

void* uwr_extract_ptr(proscenia_script_host_t* h, const proscenia_value_t& v) {
    if (v.kind == PROSCENIA_VAL_PTR) return v.as.ptr;
    if (v.kind == PROSCENIA_VAL_U64) {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(v.as.u64));
    }
    if (v.kind == PROSCENIA_VAL_I64) {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(v.as.i64));
    }
    if (v.kind == PROSCENIA_VAL_OBJECT && v.as.obj != PROSCENIA_VM_HANDLE_NULL && h && h->vtable &&
        h->vtable->get_field_ptr) {
        void* ptr = nullptr;
        if (h->vtable->get_field_ptr(h, v.as.obj, "m_Ptr", &ptr) == PROSCENIA_SCRIPT_OK && ptr) {
            return ptr;
        }
        if (h->vtable->get_field_ptr(h, v.as.obj, "m_CachedPtr", &ptr) == PROSCENIA_SCRIPT_OK &&
            ptr) {
            return ptr;
        }
    }
    return nullptr;
}

std::string ab_lower_ascii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

proscenia_script_status_t ab_make_str_array(proscenia_script_host_t* h,
                                            const std::vector<std::string>& strs,
                                            proscenia_value_t* out_res,
                                            proscenia_error_buf_t* out_err) {
    if (out_res) {
        out_res->kind = PROSCENIA_VAL_OBJECT;
        out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        if (h && h->vtable && h->vtable->create_string_array) {
            std::vector<proscenia_utf8_view_t> views;
            views.reserve(strs.size());
            for (const auto& s : strs) views.push_back(proscenia_utf8_view_t{s.data(), s.size()});
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_string_array(h, views.empty() ? nullptr : views.data(),
                                               views.size(), &arr,
                                               out_err) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = arr;
            }
        }
    }
    return PROSCENIA_SCRIPT_OK;
}

std::string read_managed_string_utf8(proscenia_script_host_t* host, proscenia_vm_object_t str_obj,
                                     size_t max_chars) {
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

float wrap_curve_time(float t, float t0, float t1, int32_t mode) {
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

float eval_anim_curve(const NativeAnimCurve& c, float t) {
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
bool read_animation_curve_binary(BinaryReader& r, NativeAnimCurve& out,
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

bool populate_managed_anim_curve(proscenia_script_host_t* host, proscenia_vm_object_t obj,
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

Color eval_gradient(const NativeGradient& g, float t) {
    const float ct = std::clamp(t, 0.0f, 1.0f);
    const uint8_t nck = std::clamp<uint8_t>(g.num_color_keys, 0u, 8u);
    const uint8_t nak = std::clamp<uint8_t>(g.num_alpha_keys, 0u, 8u);
    float r = 1.0f, gr = 1.0f, b = 1.0f, a = 1.0f;
    if (nck > 0u) {
        if (nck == 1u || ct <= static_cast<float>(g.ctime[0]) / 65535.0f) {
            r = g.keys[0].r;
            gr = g.keys[0].g;
            b = g.keys[0].b;
        } else if (ct >= static_cast<float>(g.ctime[nck - 1u]) / 65535.0f) {
            r = g.keys[nck - 1u].r;
            gr = g.keys[nck - 1u].g;
            b = g.keys[nck - 1u].b;
        } else {
            for (uint8_t i = 0; i + 1u < nck; ++i) {
                const float t0 = static_cast<float>(g.ctime[i]) / 65535.0f;
                const float t1 = static_cast<float>(g.ctime[i + 1u]) / 65535.0f;
                if (ct <= t1 || i + 2u == nck) {
                    if (g.mode == 1) {
                        r = g.keys[i + 1u].r;
                        gr = g.keys[i + 1u].g;
                        b = g.keys[i + 1u].b;
                    } else {
                        const float span = std::max(1e-6f, t1 - t0);
                        const float u = std::clamp((ct - t0) / span, 0.0f, 1.0f);
                        r = g.keys[i].r + (g.keys[i + 1u].r - g.keys[i].r) * u;
                        gr = g.keys[i].g + (g.keys[i + 1u].g - g.keys[i].g) * u;
                        b = g.keys[i].b + (g.keys[i + 1u].b - g.keys[i].b) * u;
                    }
                    break;
                }
            }
        }
    }
    if (nak > 0u) {
        if (nak == 1u || ct <= static_cast<float>(g.atime[0]) / 65535.0f) {
            a = g.keys[0].a;
        } else if (ct >= static_cast<float>(g.atime[nak - 1u]) / 65535.0f) {
            a = g.keys[nak - 1u].a;
        } else {
            for (uint8_t i = 0; i + 1u < nak; ++i) {
                const float t0 = static_cast<float>(g.atime[i]) / 65535.0f;
                const float t1 = static_cast<float>(g.atime[i + 1u]) / 65535.0f;
                if (ct <= t1 || i + 2u == nak) {
                    if (g.mode == 1) {
                        a = g.keys[i + 1u].a;
                    } else {
                        const float span = std::max(1e-6f, t1 - t0);
                        const float u = std::clamp((ct - t0) / span, 0.0f, 1.0f);
                        a = g.keys[i].a + (g.keys[i + 1u].a - g.keys[i].a) * u;
                    }
                    break;
                }
            }
        }
    }
    return Color{r, gr, b, a};
}

// Unity Gradient binary layout:
// - Unity 2022.2+: 8 x ColorRGBAf (128B) + 8 x uint16 ctime (16B) + 8 x uint16 atime (16B) +
//   uint8 m_Mode + int8 m_ColorSpace + uint8 m_NumColorKeys + uint8 m_NumAlphaKeys = 164B.
// - Pre-2022.2: 8 x Color32 (32B) + 8 x uint16 ctime (16B) + 8 x uint16 atime (16B) +
//   int32 m_Mode + uint8 m_NumColorKeys + uint8 m_NumAlphaKeys + 2B align = 72B.
bool read_gradient_binary(BinaryReader& r, const UnityVersion& ver, NativeGradient& out,
                          std::string& stop_reason) {
    const bool hdr_keys = (ver.major > 2022) || (ver.major == 2022 && ver.minor >= 2);
    const size_t need = hdr_keys ? 164u : 72u;
    if (r.remaining() < need) {
        stop_reason = "eof_gradient";
        return false;
    }
    if (hdr_keys) {
        for (int i = 0; i < 8; ++i) {
            auto c0 = r.read_f32();
            auto c1 = r.read_f32();
            auto c2 = r.read_f32();
            auto c3 = r.read_f32();
            if (!c0 || !c1 || !c2 || !c3) {
                stop_reason = "eof_gradient_key";
                return false;
            }
            out.keys[i] = Color{c0.value(), c1.value(), c2.value(), c3.value()};
        }
    } else {
        for (int i = 0; i < 8; ++i) {
            auto rgba = r.read_u32();
            if (!rgba) {
                stop_reason = "eof_gradient_key";
                return false;
            }
            const uint32_t v = rgba.value();
            out.keys[i] = Color{
                static_cast<float>(v & 0xFFu) / 255.0f,
                static_cast<float>((v >> 8u) & 0xFFu) / 255.0f,
                static_cast<float>((v >> 16u) & 0xFFu) / 255.0f,
                static_cast<float>((v >> 24u) & 0xFFu) / 255.0f,
            };
        }
    }
    auto read_u16_ord = [&]() -> std::optional<uint16_t> {
        auto b0 = r.read_u8();
        auto b1 = r.read_u8();
        if (!b0 || !b1) return std::nullopt;
        if (r.byte_order() == ByteOrder::Big) {
            return static_cast<uint16_t>((static_cast<uint16_t>(b0.value()) << 8u) | b1.value());
        }
        return static_cast<uint16_t>(b0.value() | (static_cast<uint16_t>(b1.value()) << 8u));
    };
    for (int i = 0; i < 8; ++i) {
        auto ct = read_u16_ord();
        if (!ct) {
            stop_reason = "eof_gradient_ctime";
            return false;
        }
        out.ctime[i] = ct.value();
    }
    for (int i = 0; i < 8; ++i) {
        auto at = read_u16_ord();
        if (!at) {
            stop_reason = "eof_gradient_atime";
            return false;
        }
        out.atime[i] = at.value();
    }
    if (hdr_keys) {
        auto mode = r.read_u8();
        auto cs = r.read_u8();
        auto nck = r.read_u8();
        auto nak = r.read_u8();
        if (!mode || !cs || !nck || !nak) {
            stop_reason = "eof_gradient_tail";
            return false;
        }
        out.mode = static_cast<int32_t>(mode.value());
        out.color_space = static_cast<int8_t>(cs.value());
        out.num_color_keys = std::min<uint8_t>(nck.value(), 8u);
        out.num_alpha_keys = std::min<uint8_t>(nak.value(), 8u);
    } else {
        auto mode = r.read_i32();
        auto nck = r.read_u8();
        auto nak = r.read_u8();
        if (!mode || !nck || !nak) {
            stop_reason = "eof_gradient_tail";
            return false;
        }
        out.mode = mode.value();
        out.color_space = -1;
        out.num_color_keys = std::min<uint8_t>(nck.value(), 8u);
        out.num_alpha_keys = std::min<uint8_t>(nak.value(), 8u);
        if (!r.align(4u)) {
            stop_reason = "eof_gradient_align";
            return false;
        }
    }
    return true;
}

bool populate_managed_gradient(proscenia_script_host_t* host, proscenia_vm_object_t obj,
                               const NativeGradient& parsed) {
    if (!host || !host->vtable || obj == PROSCENIA_VM_HANDLE_NULL) return false;
    void* ptr = nullptr;
    if (host->vtable->get_field_ptr &&
        host->vtable->get_field_ptr(host, obj, "m_Ptr", &ptr) == PROSCENIA_SCRIPT_OK && ptr) {
        *static_cast<NativeGradient*>(ptr) = parsed;
        return true;
    }
    auto* grad = new NativeGradient(parsed);
    if (host->vtable->set_field_ptr &&
        host->vtable->set_field_ptr(host, obj, "m_Ptr", grad) == PROSCENIA_SCRIPT_OK) {
        return true;
    }
    delete grad;
    return false;
}

uint32_t unity_string_to_hash(std::string_view s) {
    // Public Unity Animator.StringToHash matches CRC-32 (IEEE 802.3 polynomial 0xEDB88320).
    return unity_crc32(s);
}

uint32_t unity_crc32(std::string_view s) {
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
            invoke_after_deserialize();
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
                if (fd && (fd->kind == PROSCENIA_FIELD_ARRAY || fd->kind == PROSCENIA_FIELD_LIST) &&
                    (fd->elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS ||
                     fd->elem_kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE) &&
                    fd->value_class != PROSCENIA_VM_HANDLE_NULL && host_->vtable->create_object &&
                    host_->vtable->set_field_list_or_array) {
                    if (!consume('[')) return false;
                    std::vector<proscenia_value_t> elems;
                    std::vector<proscenia_vm_gc_handle_t> elem_pins;
                    auto release_elem_pins = [&]() {
                        if (host_ && host_->vtable && host_->vtable->release_handle) {
                            for (auto gh : elem_pins) {
                                if (gh != PROSCENIA_VM_HANDLE_NULL) {
                                    (void)host_->vtable->release_handle(host_, gh);
                                }
                            }
                        }
                        elem_pins.clear();
                    };
                    skip_ws();
                    if (!consume(']')) {
                        while (pos_ < src_.size()) {
                            skip_ws();
                            if (peek() == '{') {
                                proscenia_vm_object_t elem_obj = PROSCENIA_VM_HANDLE_NULL;
                                if (host_->vtable->create_object(host_, fd->value_class, &elem_obj,
                                                                 out_err) == PROSCENIA_SCRIPT_OK &&
                                    elem_obj != PROSCENIA_VM_HANDLE_NULL) {
                                    if (host_->vtable->retain_handle) {
                                        proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
                                        if (host_->vtable->retain_handle(host_, elem_obj, 0, &gh) ==
                                                PROSCENIA_SCRIPT_OK &&
                                            gh != PROSCENIA_VM_HANDLE_NULL) {
                                            elem_pins.push_back(gh);
                                        }
                                    }
                                    if (fd->elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                                        invoke_default_ctor(fd->value_class, elem_obj);
                                    }
                                    SimpleJsonPopulator sub(src_.substr(pos_), host_, elem_obj);
                                    if (!sub.populate_object(out_err)) {
                                        release_elem_pins();
                                        return false;
                                    }
                                    pos_ += sub.pos_;
                                    proscenia_value_t ev{};
                                    ev.kind = PROSCENIA_VAL_OBJECT;
                                    ev.as.obj = elem_obj;
                                    elems.push_back(ev);
                                } else {
                                    if (!skip_value()) {
                                        release_elem_pins();
                                        return false;
                                    }
                                }
                            } else {
                                if (!skip_value()) {
                                    release_elem_pins();
                                    return false;
                                }
                            }
                            skip_ws();
                            if (consume(',')) continue;
                            if (!consume(']')) {
                                release_elem_pins();
                                return false;
                            }
                            break;
                        }
                    }
                    (void)host_->vtable->set_field_list_or_array(
                        host_, target_, fd->field_id, fd->kind, fd->value_class, fd->elem_kind,
                        elems.data(), elems.size());
                    release_elem_pins();
                } else if (fd && (fd->kind == PROSCENIA_FIELD_ARRAY || fd->kind == PROSCENIA_FIELD_LIST) &&
                           fd->elem_kind != PROSCENIA_FIELD_STRING &&
                           fd->elem_kind != PROSCENIA_FIELD_UNSUPPORTED &&
                           host_->vtable->set_field_list_or_array) {
                    if (!consume('[')) return false;
                    std::vector<proscenia_value_t> elems;
                    skip_ws();
                    if (!consume(']')) {
                        while (pos_ < src_.size()) {
                            skip_ws();
                            const char ec = peek();
                            proscenia_value_t ev{};
                            if (fd->elem_kind == PROSCENIA_FIELD_BOOL && (ec == 't' || ec == 'f')) {
                                std::string tok;
                                if (!parse_literal(tok)) return false;
                                ev.kind = PROSCENIA_VAL_BOOL;
                                ev.as.b = (tok == "true") ? 1u : 0u;
                                elems.push_back(ev);
                            } else if ((fd->elem_kind == PROSCENIA_FIELD_F32 ||
                                        fd->elem_kind == PROSCENIA_FIELD_F64) &&
                                       (ec == '-' || (ec >= '0' && ec <= '9'))) {
                                std::string tok;
                                if (!parse_literal(tok)) return false;
                                if (fd->elem_kind == PROSCENIA_FIELD_F32) {
                                    ev.kind = PROSCENIA_VAL_F32;
                                    ev.as.f32 = std::strtof(tok.c_str(), nullptr);
                                } else {
                                    ev.kind = PROSCENIA_VAL_F64;
                                    ev.as.f64 = std::strtod(tok.c_str(), nullptr);
                                }
                                elems.push_back(ev);
                            } else if ((fd->elem_kind == PROSCENIA_FIELD_I8 ||
                                        fd->elem_kind == PROSCENIA_FIELD_U8 ||
                                        fd->elem_kind == PROSCENIA_FIELD_I16 ||
                                        fd->elem_kind == PROSCENIA_FIELD_U16 ||
                                        fd->elem_kind == PROSCENIA_FIELD_CHAR ||
                                        fd->elem_kind == PROSCENIA_FIELD_I32 ||
                                        fd->elem_kind == PROSCENIA_FIELD_U32 ||
                                        fd->elem_kind == PROSCENIA_FIELD_I64 ||
                                        fd->elem_kind == PROSCENIA_FIELD_U64) &&
                                       (ec == '-' || (ec >= '0' && ec <= '9'))) {
                                std::string tok;
                                if (!parse_literal(tok)) return false;
                                if (fd->elem_kind == PROSCENIA_FIELD_U64) {
                                    ev.kind = PROSCENIA_VAL_U64;
                                    ev.as.u64 = std::strtoull(tok.c_str(), nullptr, 10);
                                } else if (fd->elem_kind == PROSCENIA_FIELD_I64) {
                                    ev.kind = PROSCENIA_VAL_I64;
                                    ev.as.i64 = std::strtoll(tok.c_str(), nullptr, 10);
                                } else {
                                    ev.kind = PROSCENIA_VAL_I32;
                                    ev.as.i32 = static_cast<int32_t>(std::strtoll(tok.c_str(), nullptr, 10));
                                }
                                elems.push_back(ev);
                            } else {
                                if (!skip_value()) return false;
                            }
                            skip_ws();
                            if (consume(',')) continue;
                            if (!consume(']')) return false;
                            break;
                        }
                    }
                    (void)host_->vtable->set_field_list_or_array(
                        host_, target_, fd->field_id, fd->kind, fd->value_class, fd->elem_kind,
                        elems.data(), elems.size());
                } else {
                    std::vector<std::string> items;
                    if (!parse_string_array(items)) return false;
                    if (fd && fd->kind == PROSCENIA_FIELD_LIST &&
                        fd->elem_kind == PROSCENIA_FIELD_STRING &&
                        host_->vtable->set_field_list_or_array) {
                        std::vector<proscenia_value_t> elems;
                        elems.reserve(items.size());
                        for (const auto& s : items) {
                            proscenia_value_t ev{};
                            ev.kind = PROSCENIA_VAL_UTF8_VIEW;
                            ev.as.utf8 = {s.data(), s.size()};
                            elems.push_back(ev);
                        }
                        (void)host_->vtable->set_field_list_or_array(
                            host_, target_, fd->field_id, fd->kind, fd->value_class, fd->elem_kind,
                            elems.data(), elems.size());
                    } else if (host_->vtable->create_string_array &&
                               host_->vtable->set_field_object) {
                        std::vector<proscenia_utf8_view_t> views;
                        views.reserve(items.size());
                        for (const auto& s : items) {
                            views.push_back({s.data(), s.size()});
                        }
                        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
                        if (host_->vtable->create_string_array(host_, views.data(), views.size(),
                                                               &arr, out_err) ==
                            PROSCENIA_SCRIPT_OK) {
                            (void)host_->vtable->set_field_object(host_, target_, key.c_str(), arr);
                        }
                    }
                }
            } else if (c == '{') {
                if (fd &&
                    (fd->kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS ||
                     fd->kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE) &&
                    fd->value_class != PROSCENIA_VM_HANDLE_NULL && host_->vtable->create_object &&
                    host_->vtable->set_field_data) {
                    proscenia_vm_object_t sub_obj = PROSCENIA_VM_HANDLE_NULL;
                    if (host_->vtable->create_object(host_, fd->value_class, &sub_obj, out_err) ==
                            PROSCENIA_SCRIPT_OK &&
                        sub_obj != PROSCENIA_VM_HANDLE_NULL) {
                        proscenia_vm_gc_handle_t sub_pin = PROSCENIA_VM_HANDLE_NULL;
                        if (host_->vtable->retain_handle) {
                            (void)host_->vtable->retain_handle(host_, sub_obj, 0, &sub_pin);
                        }
                        if (fd->kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                            invoke_default_ctor(fd->value_class, sub_obj);
                        }
                        SimpleJsonPopulator sub(src_.substr(pos_), host_, sub_obj);
                        const bool sub_ok = sub.populate_object(out_err);
                        if (sub_ok) {
                            pos_ += sub.pos_;
                            (void)host_->vtable->set_field_data(host_, target_, fd->field_id,
                                                                fd->kind, &sub_obj,
                                                                sizeof(sub_obj));
                        }
                        if (sub_pin != PROSCENIA_VM_HANDLE_NULL && host_->vtable->release_handle) {
                            (void)host_->vtable->release_handle(host_, sub_pin);
                        }
                        if (!sub_ok) return false;
                    } else {
                        if (!skip_value()) return false;
                    }
                } else {
                    if (!skip_value()) return false;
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
            if (!consume('}')) return false;
            invoke_after_deserialize();
            return true;
        }
        return false;
    }

private:
    void invoke_default_ctor(proscenia_vm_class_t cls, proscenia_vm_object_t obj) {
        if (!host_ || !host_->vtable || !host_->vtable->find_method ||
            !host_->vtable->invoke_method || cls == PROSCENIA_VM_HANDLE_NULL ||
            obj == PROSCENIA_VM_HANDLE_NULL) {
            return;
        }
        proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
        if (host_->vtable->find_method(host_, cls, ".ctor", 0u, &m) == PROSCENIA_SCRIPT_OK &&
            m != PROSCENIA_VM_HANDLE_NULL) {
            char ebuf[128] = {};
            proscenia_error_buf_t err{ebuf, sizeof(ebuf)};
            (void)host_->vtable->invoke_method(host_, m, obj, 0u, nullptr, nullptr, &err);
        }
    }

    void invoke_after_deserialize() {
        if (!host_ || !host_->vtable || !host_->vtable->get_object_class ||
            !host_->vtable->find_method || !host_->vtable->invoke_method ||
            target_ == PROSCENIA_VM_HANDLE_NULL) {
            return;
        }
        proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
        if (host_->vtable->get_object_class(host_, target_, &cls) != PROSCENIA_SCRIPT_OK ||
            cls == PROSCENIA_VM_HANDLE_NULL) {
            return;
        }
        static const char* kNames[2] = {
            "OnAfterDeserialize",
            "UnityEngine.ISerializationCallbackReceiver.OnAfterDeserialize",
        };
        for (const char* nm : kNames) {
            proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
            if (host_->vtable->find_method(host_, cls, nm, 0u, &m) == PROSCENIA_SCRIPT_OK &&
                m != PROSCENIA_VM_HANDLE_NULL) {
                char ebuf[256] = {};
                proscenia_error_buf_t err{ebuf, sizeof(ebuf)};
                if (host_->vtable->invoke_method(host_, m, target_, 0u, nullptr, nullptr, &err) !=
                    PROSCENIA_SCRIPT_OK) {
                    log_message(LogLevel::Warning,
                                std::string("JsonUtility.OnAfterDeserialize warning: ") + ebuf);
                }
                return;
            }
        }
    }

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


bool populate_json_object(std::string_view src, proscenia_script_host_t* host,
                          proscenia_vm_object_t target, proscenia_error_buf_t* out_err) {
    SimpleJsonPopulator pop(src, host, target);
    return pop.populate_object(out_err);
}

namespace {

class SimpleJsonSerializer {
public:
    SimpleJsonSerializer(const UnityObjectBridge* bridge, proscenia_script_host_t* host,
                         bool pretty)
        : bridge_(bridge), host_(host), pretty_(pretty) {}

    std::string serialize_root(proscenia_vm_object_t obj) {
        out_.clear();
        if (!host_ || !host_->vtable || obj == PROSCENIA_VM_HANDLE_NULL) {
            return "{}";
        }
        serialize_object(obj, 0);
        return out_.empty() ? std::string("{}") : out_;
    }

private:
    void write_indent(int depth) {
        if (!pretty_) return;
        out_.push_back('\n');
        out_.append(static_cast<size_t>(depth * 4), ' ');
    }

    void append_escaped_string(std::string_view s) {
        out_.push_back('"');
        for (char raw_ch : s) {
            const unsigned char ch = static_cast<unsigned char>(raw_ch);
            switch (ch) {
                case '"': out_ += "\\\""; break;
                case '\\': out_ += "\\\\"; break;
                case '\b': out_ += "\\b"; break;
                case '\f': out_ += "\\f"; break;
                case '\n': out_ += "\\n"; break;
                case '\r': out_ += "\\r"; break;
                case '\t': out_ += "\\t"; break;
                default:
                    if (ch < 0x20u) {
                        char hex[8];
                        std::snprintf(hex, sizeof(hex), "\\u%04x", static_cast<unsigned>(ch));
                        out_ += hex;
                    } else {
                        out_.push_back(static_cast<char>(ch));
                    }
                    break;
            }
        }
        out_.push_back('"');
    }

    std::string read_vm_string(proscenia_vm_object_t str_obj) {
        if (str_obj == PROSCENIA_VM_HANDLE_NULL || !host_ || !host_->vtable) return {};
        if (host_->vtable->read_string_utf8) {
            size_t len = 0u;
            if (host_->vtable->read_string_utf8(host_, str_obj, nullptr, 0u, &len) ==
                    PROSCENIA_SCRIPT_OK &&
                len > 0u) {
                std::string buf(len, '\0');
                size_t got = 0u;
                if (host_->vtable->read_string_utf8(host_, str_obj, buf.data(), buf.size(), &got) ==
                    PROSCENIA_SCRIPT_OK) {
                    buf.resize(std::min(buf.size(), got));
                    return buf;
                }
            }
            return {};
        }
        return read_managed_string_utf8(host_, str_obj, 65536u);
    }

    void append_scalar_bytes(proscenia_field_kind_t kind, const void* ptr, size_t sz) {
        char num[64];
        switch (kind) {
            case PROSCENIA_FIELD_BOOL: {
                const uint8_t b = (sz >= 1u) ? *static_cast<const uint8_t*>(ptr) : 0u;
                out_ += (b != 0u) ? "true" : "false";
                break;
            }
            case PROSCENIA_FIELD_I8: {
                int8_t v = 0;
                if (sz >= 1u) std::memcpy(&v, ptr, 1u);
                std::snprintf(num, sizeof(num), "%d", static_cast<int>(v));
                out_ += num;
                break;
            }
            case PROSCENIA_FIELD_U8: {
                uint8_t v = 0;
                if (sz >= 1u) std::memcpy(&v, ptr, 1u);
                std::snprintf(num, sizeof(num), "%u", static_cast<unsigned>(v));
                out_ += num;
                break;
            }
            case PROSCENIA_FIELD_I16: {
                int16_t v = 0;
                if (sz >= 2u) std::memcpy(&v, ptr, 2u);
                std::snprintf(num, sizeof(num), "%d", static_cast<int>(v));
                out_ += num;
                break;
            }
            case PROSCENIA_FIELD_U16:
            case PROSCENIA_FIELD_CHAR: {
                uint16_t v = 0;
                if (sz >= 2u) std::memcpy(&v, ptr, 2u);
                std::snprintf(num, sizeof(num), "%u", static_cast<unsigned>(v));
                out_ += num;
                break;
            }
            case PROSCENIA_FIELD_I32: {
                int32_t v = 0;
                if (sz >= 4u) std::memcpy(&v, ptr, 4u);
                std::snprintf(num, sizeof(num), "%d", v);
                out_ += num;
                break;
            }
            case PROSCENIA_FIELD_U32: {
                uint32_t v = 0;
                if (sz >= 4u) std::memcpy(&v, ptr, 4u);
                std::snprintf(num, sizeof(num), "%u", v);
                out_ += num;
                break;
            }
            case PROSCENIA_FIELD_I64: {
                int64_t v = 0;
                if (sz >= 8u) std::memcpy(&v, ptr, 8u);
                std::snprintf(num, sizeof(num), "%lld", static_cast<long long>(v));
                out_ += num;
                break;
            }
            case PROSCENIA_FIELD_U64: {
                uint64_t v = 0;
                if (sz >= 8u) std::memcpy(&v, ptr, 8u);
                std::snprintf(num, sizeof(num), "%llu", static_cast<unsigned long long>(v));
                out_ += num;
                break;
            }
            case PROSCENIA_FIELD_F32: {
                float v = 0.0f;
                if (sz >= 4u) std::memcpy(&v, ptr, 4u);
                if (!std::isfinite(v)) {
                    out_ += "0.0";
                } else {
                    std::snprintf(num, sizeof(num), "%.9g", static_cast<double>(v));
                    out_ += num;
                }
                break;
            }
            case PROSCENIA_FIELD_F64: {
                double v = 0.0;
                if (sz >= 8u) std::memcpy(&v, ptr, 8u);
                if (!std::isfinite(v)) {
                    out_ += "0.0";
                } else {
                    std::snprintf(num, sizeof(num), "%.17g", v);
                    out_ += num;
                }
                break;
            }
            default: out_ += "0"; break;
        }
    }

    void append_unity_obj_ref(proscenia_vm_object_t uobj) {
        int32_t iid = 0;
        if (uobj != PROSCENIA_VM_HANDLE_NULL && bridge_ && host_ && host_->vtable &&
            host_->vtable->get_field_ptr) {
            void* ptr = nullptr;
            if (host_->vtable->get_field_ptr(host_, uobj, "m_CachedPtr", &ptr) ==
                    PROSCENIA_SCRIPT_OK &&
                ptr) {
                if (const auto* nat = bridge_->find_native(ptr)) {
                    iid = nat->instance_id;
                }
            }
        }
        out_ += "{\"instanceID\":";
        out_ += std::to_string(iid);
        out_.push_back('}');
    }

    void invoke_before_serialize(proscenia_vm_class_t cls, proscenia_vm_object_t obj) {
        if (!host_ || !host_->vtable || !host_->vtable->find_method ||
            !host_->vtable->invoke_method || cls == PROSCENIA_VM_HANDLE_NULL ||
            obj == PROSCENIA_VM_HANDLE_NULL) {
            return;
        }
        static const char* kNames[2] = {
            "OnBeforeSerialize",
            "UnityEngine.ISerializationCallbackReceiver.OnBeforeSerialize",
        };
        for (const char* nm : kNames) {
            proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
            if (host_->vtable->find_method(host_, cls, nm, 0u, &m) == PROSCENIA_SCRIPT_OK &&
                m != PROSCENIA_VM_HANDLE_NULL) {
                char ebuf[256] = {};
                proscenia_error_buf_t err{ebuf, sizeof(ebuf)};
                if (host_->vtable->invoke_method(host_, m, obj, 0u, nullptr, nullptr, &err) !=
                    PROSCENIA_SCRIPT_OK) {
                    log_message(LogLevel::Warning,
                                std::string("JsonUtility.OnBeforeSerialize warning: ") + ebuf);
                }
                return;
            }
        }
    }

    void serialize_array_elements(proscenia_vm_object_t arr_obj, size_t limit_count,
                                  proscenia_field_kind_t elem_kind,
                                  proscenia_vm_class_t elem_class, int depth) {
        out_.push_back('[');
        if (arr_obj == PROSCENIA_VM_HANDLE_NULL || !host_->vtable->get_array_data ||
            limit_count == 0u) {
            out_.push_back(']');
            return;
        }
        const void* raw_data = nullptr;
        size_t arr_len = 0u, elem_sz = 0u;
        if (host_->vtable->get_array_data(host_, arr_obj, &raw_data, &arr_len, &elem_sz) !=
                PROSCENIA_SCRIPT_OK ||
            !raw_data || elem_sz == 0u) {
            out_.push_back(']');
            return;
        }
        const size_t n = std::min(limit_count, arr_len);
        if (n == 0u) {
            out_.push_back(']');
            return;
        }
        const auto* bytes = static_cast<const uint8_t*>(raw_data);
        for (size_t i = 0; i < n; ++i) {
            if (i > 0u) out_.push_back(',');
            if (pretty_) write_indent(depth + 1);
            const uint8_t* ep = bytes + i * elem_sz;
            if (elem_kind == PROSCENIA_FIELD_STRING) {
                proscenia_vm_object_t sobj = PROSCENIA_VM_HANDLE_NULL;
                if (elem_sz >= sizeof(sobj)) std::memcpy(&sobj, ep, sizeof(sobj));
                append_escaped_string(read_vm_string(sobj));
            } else if (elem_kind == PROSCENIA_FIELD_UNITY_OBJECT) {
                proscenia_vm_object_t uobj = PROSCENIA_VM_HANDLE_NULL;
                if (elem_sz >= sizeof(uobj)) std::memcpy(&uobj, ep, sizeof(uobj));
                append_unity_obj_ref(uobj);
            } else if (elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                proscenia_vm_object_t sub = PROSCENIA_VM_HANDLE_NULL;
                if (elem_sz >= sizeof(sub)) std::memcpy(&sub, ep, sizeof(sub));
                if (sub != PROSCENIA_VM_HANDLE_NULL) {
                    serialize_object(sub, depth + 1);
                } else {
                    out_ += "{}";
                }
            } else if (elem_kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE) {
                proscenia_vm_object_t boxed = PROSCENIA_VM_HANDLE_NULL;
                if (elem_class != PROSCENIA_VM_HANDLE_NULL && host_->vtable->box_value_bytes &&
                    host_->vtable->box_value_bytes(host_, elem_class, ep, elem_sz, &boxed) ==
                        PROSCENIA_SCRIPT_OK &&
                    boxed != PROSCENIA_VM_HANDLE_NULL) {
                    serialize_object(boxed, depth + 1);
                } else {
                    out_ += "{}";
                }
            } else {
                append_scalar_bytes(elem_kind, ep, elem_sz);
            }
        }
        if (pretty_) write_indent(depth);
        out_.push_back(']');
    }

    void serialize_object(proscenia_vm_object_t obj, int depth) {
        if (depth > 16 || obj == PROSCENIA_VM_HANDLE_NULL || !host_->vtable->get_object_class ||
            !host_->vtable->get_serializable_fields || !host_->vtable->get_field_data) {
            out_ += "{}";
            return;
        }
        proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
        if (host_->vtable->get_object_class(host_, obj, &cls) != PROSCENIA_SCRIPT_OK ||
            cls == PROSCENIA_VM_HANDLE_NULL) {
            out_ += "{}";
            return;
        }
        invoke_before_serialize(cls, obj);

        size_t need = 0u;
        if (host_->vtable->get_serializable_fields(host_, cls, nullptr, 0u, &need) !=
                PROSCENIA_SCRIPT_OK ||
            need == 0u) {
            out_ += "{}";
            return;
        }
        std::vector<proscenia_field_desc_t> fields(need);
        if (host_->vtable->get_serializable_fields(host_, cls, fields.data(), need, &need) !=
            PROSCENIA_SCRIPT_OK) {
            out_ += "{}";
            return;
        }
        fields.resize(need);

        out_.push_back('{');
        bool first = true;
        for (const auto& f : fields) {
            if (!f.name || f.kind == PROSCENIA_FIELD_UNSUPPORTED) continue;
            if (!first) out_.push_back(',');
            first = false;
            if (pretty_) write_indent(depth + 1);
            append_escaped_string(f.name);
            out_.push_back(':');
            if (pretty_) out_.push_back(' ');

            if (f.kind == PROSCENIA_FIELD_STRING) {
                if (host_->vtable->read_string_utf8) {
                    proscenia_vm_object_t sobj = PROSCENIA_VM_HANDLE_NULL;
                    size_t got = 0u;
                    if (host_->vtable->get_field_data(host_, obj, f.field_id, f.kind, &sobj,
                                                      sizeof(sobj), &got) == PROSCENIA_SCRIPT_OK) {
                        append_escaped_string(read_vm_string(sobj));
                    } else {
                        out_ += "\"\"";
                    }
                } else {
                    // Mock host stores UTF-8 bytes directly in field_bytes.
                    char sbuf[512]{};
                    size_t got = 0u;
                    if (host_->vtable->get_field_data(host_, obj, f.field_id, f.kind, sbuf,
                                                      sizeof(sbuf), &got) == PROSCENIA_SCRIPT_OK) {
                        append_escaped_string(std::string_view(sbuf, got));
                    } else {
                        out_ += "\"\"";
                    }
                }
            } else if (f.kind == PROSCENIA_FIELD_UNITY_OBJECT) {
                proscenia_vm_object_t uobj = PROSCENIA_VM_HANDLE_NULL;
                size_t got = 0u;
                (void)host_->vtable->get_field_data(host_, obj, f.field_id, f.kind, &uobj,
                                                    sizeof(uobj), &got);
                append_unity_obj_ref(uobj);
            } else if (f.kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS ||
                       f.kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE) {
                proscenia_vm_object_t sub = PROSCENIA_VM_HANDLE_NULL;
                size_t got = 0u;
                if (host_->vtable->get_field_data(host_, obj, f.field_id, f.kind, &sub, sizeof(sub),
                                                  &got) == PROSCENIA_SCRIPT_OK &&
                    sub != PROSCENIA_VM_HANDLE_NULL) {
                    serialize_object(sub, depth + 1);
                } else {
                    out_ += "{}";
                }
            } else if (f.kind == PROSCENIA_FIELD_ARRAY) {
                proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
                size_t got = 0u;
                if (host_->vtable->get_field_data(host_, obj, f.field_id, f.kind, &arr, sizeof(arr),
                                                  &got) == PROSCENIA_SCRIPT_OK &&
                    arr != PROSCENIA_VM_HANDLE_NULL) {
                    serialize_array_elements(arr, static_cast<size_t>(-1), f.elem_kind,
                                             f.value_class, depth + 1);
                } else {
                    out_ += "[]";
                }
            } else if (f.kind == PROSCENIA_FIELD_LIST) {
                proscenia_vm_object_t list_obj = PROSCENIA_VM_HANDLE_NULL;
                size_t got = 0u;
                if (host_->vtable->get_field_data(host_, obj, f.field_id, f.kind, &list_obj,
                                                  sizeof(list_obj), &got) == PROSCENIA_SCRIPT_OK &&
                    list_obj != PROSCENIA_VM_HANDLE_NULL && host_->vtable->get_field_bytes) {
                    int32_t count = 0;
                    size_t csz = 0u;
                    proscenia_vm_object_t items_arr = PROSCENIA_VM_HANDLE_NULL;
                    size_t isz = 0u;
                    if (host_->vtable->get_field_bytes(host_, list_obj, "_size", &count,
                                                       sizeof(count), &csz) ==
                            PROSCENIA_SCRIPT_OK &&
                        count > 0 &&
                        host_->vtable->get_field_bytes(host_, list_obj, "_items", &items_arr,
                                                       sizeof(items_arr), &isz) ==
                            PROSCENIA_SCRIPT_OK &&
                        items_arr != PROSCENIA_VM_HANDLE_NULL) {
                        serialize_array_elements(items_arr, static_cast<size_t>(count), f.elem_kind,
                                                 f.value_class, depth + 1);
                    } else {
                        out_ += "[]";
                    }
                } else {
                    out_ += "[]";
                }
            } else {
                uint8_t sbuf[16]{};
                size_t got = 0u;
                if (host_->vtable->get_field_data(host_, obj, f.field_id, f.kind, sbuf,
                                                  sizeof(sbuf), &got) == PROSCENIA_SCRIPT_OK) {
                    append_scalar_bytes(f.kind, sbuf, got);
                } else {
                    out_ += (f.kind == PROSCENIA_FIELD_BOOL) ? "false" : "0";
                }
            }
        }
        if (!first && pretty_) write_indent(depth);
        out_.push_back('}');
    }

    const UnityObjectBridge* bridge_ = nullptr;
    proscenia_script_host_t* host_ = nullptr;
    bool pretty_ = false;
    std::string out_;
};

} // namespace

std::string serialize_json_object(const UnityObjectBridge* bridge, proscenia_script_host_t* host,
                                  proscenia_vm_object_t obj, bool pretty_print) {
    SimpleJsonSerializer ser(bridge, host, pretty_print);
    return ser.serialize_root(obj);
}

proscenia_script_status_t app_get_is_editor(void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                proscenia_value_t* out_res,
                                proscenia_error_buf_t*) {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    }

proscenia_script_status_t cam_zero_i32(void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                           proscenia_value_t* out_res,
                           proscenia_error_buf_t*) {
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = 0; }
        return PROSCENIA_SCRIPT_OK;
    }

proscenia_script_status_t canvas_null_ptr(void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        return PROSCENIA_SCRIPT_OK;
    }

proscenia_script_status_t null_obj(void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        return PROSCENIA_SCRIPT_OK;
    }

proscenia_script_status_t null_ptr(void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        return PROSCENIA_SCRIPT_OK;
    }

proscenia_script_status_t one_f32(void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                      proscenia_value_t* out_res, proscenia_error_buf_t*) {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = 1.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    }

proscenia_script_status_t rt_false(void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    }

proscenia_script_status_t rt_true(void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                      proscenia_value_t* out_res, proscenia_error_buf_t*) {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 1;
        }
        return PROSCENIA_SCRIPT_OK;
    }

proscenia_script_status_t shader_zero_f32(void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = 0.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    }

proscenia_script_status_t tr_noop(void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                      proscenia_value_t*, proscenia_error_buf_t*) {
        return PROSCENIA_SCRIPT_OK;
    }

proscenia_script_status_t zero_i32(void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    }

proscenia_script_status_t zero_i64(void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res,
                       proscenia_error_buf_t*) {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I64;
            out_res->as.i64 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    }

proscenia_script_status_t zero_u64(void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_U64;
            out_res->as.u64 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    }

} // namespace bridge_detail

proscenia_script_status_t UnityObjectBridge::icall_obj_get_name_str(void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t* out_err) {
    using namespace bridge_detail;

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
    }

proscenia_script_status_t UnityObjectBridge::icall_obj_get_name(void* ud, proscenia_script_host_t*, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) {
    using namespace bridge_detail;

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
    }

} // namespace proscenia
