#include "proscenia/engine/ui_scene_utils.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>

#include "proscenia/engine/unity_object_bridge.hpp"

namespace proscenia {

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

namespace {

// Extracts short printable glyph fallback from TMP <sprite name="X"> / <sprite="atlas" name="X">
// tags (e.g. countdown timer digits "0".."9", ":", ".").
std::string_view extract_sprite_tag_glyph(std::string_view raw_tag) noexcept {
    auto ltrim = [](std::string_view s) {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1u);
        return s;
    };
    const std::string_view t = ltrim(raw_tag);
    if (t.size() < 7u) return {};
    const auto eq_ci = [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) ==
               std::tolower(static_cast<unsigned char>(b));
    };
    static constexpr std::string_view kSprite = "sprite";
    for (size_t i = 0; i < kSprite.size(); ++i) {
        if (!eq_ci(t[i], kSprite[i])) return {};
    }
    if (t[6] != ' ' && t[6] != '\t' && t[6] != '=') return {};
    // Find case-insensitive "name=" attribute.
    size_t pos = 6u;
    while (pos + 5u <= t.size()) {
        if (eq_ci(t[pos], 'n') && eq_ci(t[pos + 1], 'a') && eq_ci(t[pos + 2], 'm') &&
            eq_ci(t[pos + 3], 'e') && t[pos + 4] == '=' &&
            (pos == 0u || t[pos - 1] == ' ' || t[pos - 1] == '\t')) {
            std::string_view v = ltrim(t.substr(pos + 5u));
            if (v.empty()) return {};
            if (v.front() == '"' || v.front() == '\'') {
                const char q = v.front();
                v.remove_prefix(1u);
                const size_t endq = v.find(q);
                if (endq == std::string_view::npos) return {};
                v = v.substr(0u, endq);
            } else {
                const size_t sp = v.find_first_of(" \t/");
                if (sp != std::string_view::npos) v = v.substr(0u, sp);
            }
            if (!v.empty() && v.size() <= 2u) {
                bool printable = true;
                for (char c : v) {
                    const unsigned char uc = static_cast<unsigned char>(c);
                    if (uc < 0x21u || uc > 0x7Eu) {
                        printable = false;
                        break;
                    }
                }
                if (printable) return v;
            }
            return {};
        }
        ++pos;
    }
    return {};
}

} // namespace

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
            } else if (const std::string_view sg = extract_sprite_tag_glyph(tag); !sg.empty()) {
                out.append(sg);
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

namespace {

int hex_digit_val(char ch) noexcept {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return -1;
}

bool parse_hex_byte(std::string_view s, uint8_t& out) noexcept {
    if (s.size() == 1u) {
        const int v = hex_digit_val(s[0]);
        if (v < 0) return false;
        out = static_cast<uint8_t>(v * 17);
        return true;
    }
    if (s.size() == 2u) {
        const int hi = hex_digit_val(s[0]);
        const int lo = hex_digit_val(s[1]);
        if (hi < 0 || lo < 0) return false;
        out = static_cast<uint8_t>((hi << 4) | lo);
        return true;
    }
    return false;
}

bool parse_hex_color(std::string_view hex, uint8_t& r, uint8_t& g, uint8_t& b, uint8_t& a,
                     bool& has_a) noexcept {
    has_a = false;
    a = 255u;
    if (hex.size() == 3u || hex.size() == 4u) {
        if (!parse_hex_byte(hex.substr(0u, 1u), r) || !parse_hex_byte(hex.substr(1u, 1u), g) ||
            !parse_hex_byte(hex.substr(2u, 1u), b)) {
            return false;
        }
        if (hex.size() == 4u) {
            if (!parse_hex_byte(hex.substr(3u, 1u), a)) return false;
            has_a = true;
        }
        return true;
    }
    if (hex.size() == 6u || hex.size() == 8u) {
        if (!parse_hex_byte(hex.substr(0u, 2u), r) || !parse_hex_byte(hex.substr(2u, 2u), g) ||
            !parse_hex_byte(hex.substr(4u, 2u), b)) {
            return false;
        }
        if (hex.size() == 8u) {
            if (!parse_hex_byte(hex.substr(6u, 2u), a)) return false;
            has_a = true;
        }
        return true;
    }
    return false;
}

bool parse_named_color(std::string_view name, uint8_t& r, uint8_t& g, uint8_t& b) noexcept {
    // Standard Unity UGUI / TextMeshPro rich-text named colors (public Unity docs).
    struct NamedRgb {
        std::string_view name;
        uint8_t r, g, b;
    };
    static constexpr std::array<NamedRgb, 23> kNamed{{
        {"aqua", 0u, 255u, 255u},
        {"black", 0u, 0u, 0u},
        {"blue", 0u, 0u, 255u},
        {"brown", 165u, 42u, 42u},
        {"cyan", 0u, 255u, 255u},
        {"darkblue", 0u, 0u, 160u},
        {"fuchsia", 255u, 0u, 255u},
        {"gray", 128u, 128u, 128u},
        {"green", 0u, 128u, 0u},
        {"grey", 128u, 128u, 128u},
        {"lightblue", 173u, 216u, 230u},
        {"lime", 0u, 255u, 0u},
        {"magenta", 255u, 0u, 255u},
        {"maroon", 128u, 0u, 0u},
        {"navy", 0u, 0u, 128u},
        {"olive", 128u, 128u, 0u},
        {"orange", 255u, 165u, 0u},
        {"purple", 128u, 0u, 128u},
        {"red", 255u, 0u, 0u},
        {"silver", 192u, 192u, 192u},
        {"teal", 0u, 128u, 128u},
        {"white", 255u, 255u, 255u},
        {"yellow", 255u, 255u, 0u},
    }};
    for (const auto& e : kNamed) {
        if (e.name == name) {
            r = e.r;
            g = e.g;
            b = e.b;
            return true;
        }
    }
    return false;
}

std::string_view trim_ascii_and_quotes(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1u);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1u);
    if (s.size() >= 2u && ((s.front() == '"' && s.back() == '"') ||
                           (s.front() == '\'' && s.back() == '\''))) {
        s.remove_prefix(1u);
        s.remove_suffix(1u);
    }
    return s;
}

} // namespace

RichTextAlpha parse_rich_text_alpha(std::string_view in) {
    RichTextAlpha res{};
    res.clean.reserve(in.size());
    res.char_alpha.reserve(in.size());
    res.char_color.reserve(in.size());
    res.char_size.reserve(in.size());

    struct ColorStackEntry {
        uint8_t r = 255u;
        uint8_t g = 255u;
        uint8_t b = 255u;
        bool has_alpha = false;
        uint8_t alpha = 255u;
        uint8_t prev_alpha = 255u;
        bool prev_explicit_alpha = false;
    };
    std::vector<ColorStackEntry> color_stack;
    std::vector<RichTextSize> size_stack;
    uint8_t cur_alpha = 255u;
    bool explicit_alpha = false;
    bool in_tag = false;
    std::string tag;

    auto current_color = [&]() -> RichTextColor {
        if (color_stack.empty()) return RichTextColor{};
        const auto& top = color_stack.back();
        return RichTextColor{top.r, top.g, top.b, 1u};
    };
    auto current_size = [&]() -> RichTextSize {
        return size_stack.empty() ? RichTextSize{} : size_stack.back();
    };

    auto push_color = [&](uint8_t r, uint8_t g, uint8_t b, bool has_a, uint8_t a) {
        ColorStackEntry entry{};
        entry.r = r;
        entry.g = g;
        entry.b = b;
        entry.has_alpha = has_a;
        entry.alpha = a;
        entry.prev_alpha = cur_alpha;
        entry.prev_explicit_alpha = explicit_alpha;
        color_stack.push_back(entry);
        if (has_a) {
            cur_alpha = a;
            explicit_alpha = false;
        } else if (!explicit_alpha) {
            cur_alpha = 255u;
        }
    };

    size_t i = 0;
    while (i < in.size()) {
        const char ch = in[i];
        if (ch == '<') {
            in_tag = true;
            tag.clear();
            ++i;
            continue;
        }
        if (ch == '>' && in_tag) {
            in_tag = false;
            const std::string low = to_lower_ascii(tag);
            const std::string_view tv = trim_ascii_and_quotes(low);
            if (tv == "br" || tv == "br/" || tv == "br /") {
                res.clean.push_back('\n');
                res.char_alpha.push_back(cur_alpha);
                res.char_color.push_back(current_color());
                res.char_size.push_back(current_size());
            } else if (const std::string_view sg = extract_sprite_tag_glyph(tag); !sg.empty()) {
                for (char sc : sg) {
                    res.clean.push_back(sc);
                    res.char_alpha.push_back(cur_alpha);
                    res.char_color.push_back(current_color());
                    res.char_size.push_back(current_size());
                }
            } else if (tv == "/size") {
                if (!size_stack.empty()) size_stack.pop_back();
            } else if (tv.starts_with("size=")) {
                std::string_view sv = trim_ascii_and_quotes(tv.substr(5u));
                if (!sv.empty()) {
                    bool is_pct = false;
                    bool is_em = false;
                    bool is_delta = (sv.front() == '+' || sv.front() == '-');
                    if (sv.ends_with("%")) {
                        is_pct = true;
                        sv.remove_suffix(1u);
                    } else if (sv.ends_with("em")) {
                        is_em = true;
                        sv.remove_suffix(2u);
                    } else if (sv.ends_with("px")) {
                        sv.remove_suffix(2u);
                    }
                    std::string num_str(sv);
                    char* endp = nullptr;
                    const float val = std::strtof(num_str.c_str(), &endp);
                    if (endp && endp != num_str.c_str() && std::isfinite(val)) {
                        RichTextSize rs{};
                        if (is_pct) {
                            rs.mode = 1u;
                            rs.value = std::clamp(val * 0.01f, 0.1f, 8.0f);
                        } else if (is_em) {
                            rs.mode = 1u;
                            rs.value = std::clamp(val, 0.1f, 8.0f);
                        } else if (is_delta) {
                            rs.mode = 3u;
                            rs.value = val;
                        } else if (val > 0.0f) {
                            rs.mode = 2u;
                            rs.value = val;
                        }
                        if (rs.mode != 0u) size_stack.push_back(rs);
                    }
                }
            } else if (tv == "/alpha") {
                explicit_alpha = false;
                if (!color_stack.empty() && color_stack.back().has_alpha) {
                    cur_alpha = color_stack.back().alpha;
                } else {
                    cur_alpha = 255u;
                }
            } else if (tv.starts_with("alpha=")) {
                std::string_view av = trim_ascii_and_quotes(tv.substr(6u));
                if (!av.empty() && av.front() == '#') av.remove_prefix(1u);
                uint8_t parsed = 255u;
                if (parse_hex_byte(av, parsed)) {
                    cur_alpha = parsed;
                    explicit_alpha = true;
                }
            } else if (tv == "/color") {
                if (!color_stack.empty()) {
                    const auto popped = color_stack.back();
                    color_stack.pop_back();
                    if (!explicit_alpha) {
                        cur_alpha = popped.prev_alpha;
                        explicit_alpha = popped.prev_explicit_alpha;
                    }
                }
            } else if (tv.starts_with("color=")) {
                const std::string_view cv = trim_ascii_and_quotes(tv.substr(6u));
                uint8_t r = 255u, g = 255u, b = 255u, a = 255u;
                bool has_a = false;
                if (!cv.empty() && cv.front() == '#') {
                    if (parse_hex_color(cv.substr(1u), r, g, b, a, has_a)) {
                        push_color(r, g, b, has_a, a);
                    }
                } else if (parse_named_color(cv, r, g, b)) {
                    push_color(r, g, b, false, 255u);
                }
            } else if (tv.size() >= 4u && tv.front() == '#') {
                // TextMeshPro shorthand <#RGB>, <#RGBA>, <#RRGGBB>, <#RRGGBBAA>.
                uint8_t r = 255u, g = 255u, b = 255u, a = 255u;
                bool has_a = false;
                if (parse_hex_color(tv.substr(1u), r, g, b, a, has_a)) {
                    push_color(r, g, b, has_a, a);
                }
            }
            ++i;
            continue;
        }
        if (in_tag) {
            tag.push_back(ch);
            ++i;
            continue;
        }
        const uint8_t b0 = static_cast<uint8_t>(ch);
        size_t len = 1u;
        if ((b0 & 0xE0u) == 0xC0u && i + 1u < in.size()) len = 2u;
        else if ((b0 & 0xF0u) == 0xE0u && i + 2u < in.size()) len = 3u;
        else if ((b0 & 0xF8u) == 0xF0u && i + 3u < in.size()) len = 4u;
        if (ch != '\r') {
            res.clean.append(in.data() + i, len);
            res.char_alpha.push_back(cur_alpha);
            res.char_color.push_back(current_color());
            res.char_size.push_back(current_size());
        }
        i += len;
    }

    while (!res.clean.empty() &&
           (res.clean.back() == ' ' || res.clean.back() == '\t' || res.clean.back() == '\r' ||
            res.clean.back() == '\n')) {
        res.clean.pop_back();
        if (!res.char_alpha.empty()) res.char_alpha.pop_back();
        if (!res.char_color.empty()) res.char_color.pop_back();
        if (!res.char_size.empty()) res.char_size.pop_back();
    }
    res.has_alpha = false;
    for (uint8_t a : res.char_alpha) {
        if (a < 255u) {
            res.has_alpha = true;
            break;
        }
    }
    res.has_size = false;
    for (const auto& cs : res.char_size) {
        if (cs.mode != 0u) {
            res.has_size = true;
            break;
        }
    }

    // Determine whether visible (non-whitespace) codepoints use inline <color> overrides,
    // and whether a single uniform override covers the entire visible text.
    bool saw_visible = false;
    bool all_overridden = true;
    bool same_override = true;
    uint8_t first_r = 255u, first_g = 255u, first_b = 255u;
    bool have_first = false;
    size_t cp_idx = 0;
    for (size_t pos = 0; pos < res.clean.size() && cp_idx < res.char_color.size(); ++cp_idx) {
        const uint8_t b0 = static_cast<uint8_t>(res.clean[pos]);
        size_t len = 1u;
        if ((b0 & 0xE0u) == 0xC0u && pos + 1u < res.clean.size()) len = 2u;
        else if ((b0 & 0xF0u) == 0xE0u && pos + 2u < res.clean.size()) len = 3u;
        else if ((b0 & 0xF8u) == 0xF0u && pos + 3u < res.clean.size()) len = 4u;
        const bool is_ws = (len == 1u && (res.clean[pos] == ' ' || res.clean[pos] == '\t' ||
                                          res.clean[pos] == '\n' || res.clean[pos] == '\r'));
        pos += len;
        if (is_ws) continue;
        saw_visible = true;
        const auto& cc = res.char_color[cp_idx];
        if (!cc.has_override) {
            all_overridden = false;
        } else {
            res.has_color = true;
            if (!have_first) {
                first_r = cc.r;
                first_g = cc.g;
                first_b = cc.b;
                have_first = true;
            } else if (cc.r != first_r || cc.g != first_g || cc.b != first_b) {
                same_override = false;
            }
        }
    }
    if (saw_visible && res.has_color && all_overridden && same_override) {
        res.uniform_color = true;
        res.uniform_r = first_r;
        res.uniform_g = first_g;
        res.uniform_b = first_b;
    }
    return res;
}

std::string quantize_and_encode_alpha_key(const std::vector<uint8_t>& char_alpha,
                                          std::vector<uint8_t>& out_quantized) {
    out_quantized.resize(char_alpha.size());
    std::string key = "|a:";
    static constexpr char kBucketChars[] = "0123456789abcdefg";
    auto to_bucket = [](uint8_t a) noexcept -> uint8_t {
        if (a == 0u) return 0u;
        if (a == 255u) return 16u;
        return static_cast<uint8_t>(1u + ((static_cast<uint32_t>(a - 1u) * 14u + 126u) / 253u));
    };
    auto bucket_to_alpha = [](uint8_t q) noexcept -> uint8_t {
        if (q == 0u) return 0u;
        if (q >= 16u) return 255u;
        return static_cast<uint8_t>((static_cast<uint32_t>(q) * 255u + 8u) / 16u);
    };
    size_t i = 0;
    while (i < char_alpha.size()) {
        const uint8_t q = to_bucket(char_alpha[i]);
        const uint8_t qa = bucket_to_alpha(q);
        size_t j = i;
        while (j < char_alpha.size() && to_bucket(char_alpha[j]) == q) {
            out_quantized[j] = qa;
            ++j;
        }
        key.push_back(kBucketChars[q]);
        if (j - i > 1u) {
            key.push_back('x');
            key += std::to_string(j - i);
        }
        if (j < char_alpha.size()) key.push_back(',');
        i = j;
    }
    return key;
}

std::string normalize_font_key(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        if (ch == ' ' || ch == '-' || ch == '_' || ch == '.') continue;
        const unsigned char u = static_cast<unsigned char>(ch);
        out.push_back((u >= 'A' && u <= 'Z') ? static_cast<char>(u + 32u) : ch);
    }
    if (out.size() > 3u && out.ends_with("sdf")) out.resize(out.size() - 3u);
    return out;
}

UiTextAlign map_text_alignment_full(int32_t unity_align, bool is_tmp) noexcept {
    UiTextAlign out{};
    if (unity_align < 0) return out;
    if (is_tmp) {
        const int32_t h = unity_align & 0xFF;
        if (h == 1) out.horiz = 0;
        else if (h == 4) out.horiz = 2;
        else if (h == 8) out.horiz = 3;
        else out.horiz = 1;

        const int32_t v = unity_align & 0xFF00;
        // Per public TMPro.VerticalAlignmentOptions documentation:
        // Top (0x0100) aligns to top, Bottom (0x0400) aligns to bottom, while Middle (0x0200),
        // Baseline (0x0800), Midline (0x1000), and Capline (0x2000) align around vertical center.
        if (v & 0x0100) out.vert = 0;      // Top
        else if (v & 0x0400) out.vert = 2; // Bottom
        else out.vert = 1;                 // Middle / Baseline / Midline / Capline / GeoAligned
        return out;
    }
    out.horiz = std::clamp(unity_align % 3, 0, 2);
    out.vert = std::clamp(unity_align / 3, 0, 2);
    return out;
}

bool is_tmp_text_component(const NativeAssetObject& comp) noexcept {
    return comp.ui_is_tmp ||
           comp.script_full_name.find("TMP") != std::string::npos ||
           comp.script_full_name.find("TMPro") != std::string::npos ||
           comp.script_full_name.find("TextMeshPro") != std::string::npos;
}

Rect intersect_rect(const Rect& a, const Rect& b) noexcept {
    const float x0 = std::max(a.x, b.x);
    const float y0 = std::max(a.y, b.y);
    const float x1 = std::min(a.x + a.width, b.x + b.width);
    const float y1 = std::min(a.y + a.height, b.y + b.height);
    if (x1 <= x0 || y1 <= y0) return Rect{x0, y0, 0.0f, 0.0f};
    return Rect{x0, y0, x1 - x0, y1 - y0};
}

float quat_to_screen_rotation_rad(const Quat& q) noexcept {
    const float siny_cosp = 2.0f * (q.w * q.z + q.x * q.y);
    const float cosy_cosp = 1.0f - 2.0f * (q.y * q.y + q.z * q.z);
    return -std::atan2(siny_cosp, cosy_cosp);
}

float compute_slider_norm(const Rect& track, int32_t dir, float gx, float gy) noexcept {
    if (dir == 2 || dir == 3) {
        if (track.height <= 1.0f) return 0.0f;
        const float t = std::clamp((gy - track.y) / track.height, 0.0f, 1.0f);
        return (dir == 2) ? (1.0f - t) : t;
    }
    if (track.width <= 1.0f) return 0.0f;
    const float t = std::clamp((gx - track.x) / track.width, 0.0f, 1.0f);
    return (dir == 1) ? (1.0f - t) : t;
}

Mat4d Mat4d::trs(const Vec3& t, const Quat& q, const Vec3& s) noexcept {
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

Mat4d Mat4d::mul(const Mat4d& a, const Mat4d& b) noexcept {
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

void Mat4d::transform_point(double px, double py, double pz, double& ox, double& oy,
                            double& oz) const noexcept {
    ox = m[0] * px + m[4] * py + m[8] * pz + m[12];
    oy = m[1] * px + m[5] * py + m[9] * pz + m[13];
    oz = m[2] * px + m[6] * py + m[10] * pz + m[14];
}

Mat4d compute_world_mat4d(const NativeAssetObject* go) noexcept {
    std::array<const NativeAssetObject*, 32> chain{};
    size_t count = 0;
    const auto* tr = go ? go->transform : nullptr;
    while (tr && count < chain.size()) {
        chain[count++] = tr;
        tr = tr->parent;
    }
    Mat4d w{};
    for (size_t i = count; i > 0u; --i) {
        const auto* t = chain[i - 1u];
        w = Mat4d::mul(w, Mat4d::trs(t->local_position, t->local_rotation, t->local_scale));
    }
    return w;
}

bool is_hierarchy_active(const NativeAssetObject* go) noexcept {
    if (!go || !go->active_self || go->is_prefab_template) return false;
    const auto* tr = go->transform ? go->transform->parent : nullptr;
    int guard = 0;
    while (tr && guard++ < 64) {
        if (tr->owner_go && !tr->owner_go->active_self) return false;
        tr = tr->parent;
    }
    return true;
}

void compute_world_trs_2d(const NativeAssetObject* go, float& wx, float& wy, float& wz, float& sx,
                          float& sy, float& rot_rad) noexcept {
    wx = wy = wz = rot_rad = 0.0f;
    sx = sy = 1.0f;
    const auto* tr = go ? go->transform : nullptr;
    int guard = 0;
    while (tr && guard++ < 32) {
        wx = wx * tr->local_scale.x + tr->local_position.x;
        wy = wy * tr->local_scale.y + tr->local_position.y;
        wz += tr->local_position.z;
        sx *= tr->local_scale.x;
        sy *= tr->local_scale.y;
        rot_rad += quat_to_screen_rotation_rad(tr->local_rotation);
        tr = tr->parent;
    }
}

bool has_raycast_graphic_for_handler(const NativeAssetObject* node, int depth) noexcept {
    if (!node || !node->active_self || depth > 2) return false;
    bool has_canvas = false;
    for (const auto* c : node->components) {
        if (!c || !c->enabled) continue;
        if (c->class_id == 223) has_canvas = true;
        if (depth > 0 && (c->is_button || c->is_toggle || c->is_dropdown || c->is_slider ||
                          c->is_pointer_handler)) {
            return false;
        }
    }
    if (has_canvas) return false;
    for (const auto* c : node->components) {
        if (c && c->enabled && c->ui_has_graphic && c->ui_raycast_target) {
            return true;
        }
    }
    if (!node->transform) return false;
    for (const auto* ch : node->transform->children) {
        if (!ch || !ch->owner_go || ch->class_id != 224) continue;
        if (std::fabs(ch->local_scale.x) < 1e-4f || std::fabs(ch->local_scale.y) < 1e-4f) {
            continue;
        }
        if (has_raycast_graphic_for_handler(ch->owner_go, depth + 1)) return true;
    }
    return false;
}

void insert_ui_pointer_hit(std::vector<UiHitEntry>& ui_hits, size_t canvas_hits_start,
                           const NativeAssetObject* comp, bool go_has_canvas, const Rect& hit_rect,
                           std::string_view go_name) {
    if (!comp || !comp->owner_go) return;
    if (has_raycast_graphic_for_handler(comp->owner_go, 0)) {
        ui_hits.push_back(UiHitEntry{comp, true, false, false, 0, hit_rect, hit_rect,
                                     std::string(go_name), comp->owner_go,
                                     comp->pointer_handler_mask});
    } else if (!go_has_canvas) {
        const auto ins = ui_hits.begin() +
                         static_cast<std::ptrdiff_t>(std::min(canvas_hits_start, ui_hits.size()));
        ui_hits.insert(ins, UiHitEntry{comp, true, false, false, 0, hit_rect, hit_rect,
                                       std::string(go_name), comp->owner_go,
                                       comp->pointer_handler_mask});
    }
}

namespace {

bool is_primary_selectable_comp(const NativeAssetObject* c) noexcept {
    return c && c->enabled && (c->is_slider || c->is_button || c->is_toggle || c->is_dropdown);
}

bool is_press_click_handler_comp(const NativeAssetObject* c) noexcept {
    if (!c || !c->enabled || !c->is_pointer_handler) return false;
    return (c->pointer_handler_mask & 0x0Eu) != 0u || c->pointer_handler_mask == 0u;
}

bool is_hover_handler_comp(const NativeAssetObject* c) noexcept {
    if (!c || !c->enabled || !c->is_pointer_handler) return false;
    return (c->pointer_handler_mask & 0x11u) != 0u || c->pointer_handler_mask == 0u;
}

bool is_node_raycast_interactable(const NativeAssetObject* go, bool& ignore_higher) noexcept {
    if (!go || !go->active_self) return false;
    for (const auto* c : go->components) {
        if (!c) continue;
        if (c->class_id == 223 && !c->enabled) return false;
        if (c->enabled && c->class_id == 225 && !ignore_higher) {
            if (!c->canvas_blocks_raycasts || !c->canvas_interactable) return false;
            if (c->canvas_ignore_parent_groups) ignore_higher = true;
        }
    }
    return true;
}

} // namespace

UiClickTarget resolve_ui_click_target(const std::vector<UiHitEntry>& ui_hits, float gx, float gy) {
    UiClickTarget out{};
    for (auto it = ui_hits.rbegin(); it != ui_hits.rend(); ++it) {
        if (it->is_scroll_rect) continue;
        const auto& rc = it->rect;
        if (gx < rc.x || gx > rc.x + rc.width || gy < rc.y || gy > rc.y + rc.height) {
            continue;
        }
        const NativeAssetObject* hit_go =
            it->owner_go ? it->owner_go : (it->comp ? it->comp->owner_go : nullptr);
        out.hit = true;
        out.hit_name = it->name;
        out.hit_go = hit_go;
        // Preserve synthetic unit-test entries that provide neither owner_go nor comp->owner_go.
        if (!hit_go) {
            if (!it->comp) {
                out.blocked = true;
                out.blocked_name = it->name;
                return out;
            }
            if (!it->is_pointer_only) {
                out.primary_comp = it->comp;
                out.primary_slider = it->is_slider;
                out.primary_slider_dir = it->slider_dir;
                out.primary_value_rect = it->value_rect;
            } else {
                out.pointer_comps.push_back(it->comp);
            }
            return out;
        }
        // If we directly hit a primary control entry, select it and gather sibling press/click
        // handlers on its GameObject.
        if (it->comp && !it->is_pointer_only) {
            out.primary_comp = it->comp;
            out.primary_slider = it->is_slider;
            out.primary_slider_dir = it->slider_dir;
            out.primary_value_rect = it->value_rect;
            for (const auto* sib : hit_go->components) {
                if (is_press_click_handler_comp(sib)) {
                    out.pointer_comps.push_back(sib);
                }
            }
            return out;
        }
        // If we directly hit a press/click pointer handler entry, check if a primary control
        // shares this GameObject (matching ExecuteEvents ordering), else dispatch handlers here.
        if (it->comp && it->is_pointer_only && is_press_click_handler_comp(it->comp)) {
            for (const auto* sib : hit_go->components) {
                if (is_primary_selectable_comp(sib)) {
                    out.primary_comp = sib;
                    if (sib->is_slider) {
                        for (auto it2 = ui_hits.rbegin(); it2 != ui_hits.rend(); ++it2) {
                            if (it2->comp == sib && it2->is_slider) {
                                out.primary_slider = true;
                                out.primary_slider_dir = it2->slider_dir;
                                out.primary_value_rect = it2->value_rect;
                                break;
                            }
                        }
                    }
                    break;
                }
            }
            for (const auto* sib : hit_go->components) {
                if (is_press_click_handler_comp(sib)) {
                    out.pointer_comps.push_back(sib);
                }
            }
            return out;
        }
        // Hit a child Graphic (comp == nullptr) or a hover-only pointer handler (e.g.
        // PointerStayingSpriteSwapper): bubble up the Transform hierarchy matching Unity
        // ExecuteEvents.GetEventHandler<IPointerDownHandler / IPointerClickHandler>.
        bool ignore_higher = false;
        const NativeAssetObject* cur = hit_go;
        for (int depth = 0; cur && depth < 32; ++depth) {
            if (!is_node_raycast_interactable(cur, ignore_higher)) break;
            const NativeAssetObject* found_primary = nullptr;
            std::vector<const NativeAssetObject*> found_handlers;
            for (const auto* c : cur->components) {
                if (!found_primary && is_primary_selectable_comp(c)) {
                    found_primary = c;
                }
                if (is_press_click_handler_comp(c)) {
                    found_handlers.push_back(c);
                }
            }
            if (found_primary || !found_handlers.empty()) {
                out.hit_name = cur->name_utf8;
                out.primary_comp = found_primary;
                if (found_primary && found_primary->is_slider) {
                    for (auto it2 = ui_hits.rbegin(); it2 != ui_hits.rend(); ++it2) {
                        if (it2->comp == found_primary && it2->is_slider) {
                            out.primary_slider = true;
                            out.primary_slider_dir = it2->slider_dir;
                            out.primary_value_rect = it2->value_rect;
                            break;
                        }
                    }
                }
                out.pointer_comps = std::move(found_handlers);
                return out;
            }
            cur = (cur->transform && cur->transform->parent) ? cur->transform->parent->owner_go
                                                             : nullptr;
        }
        out.blocked = true;
        out.blocked_name = it->name;
        return out;
    }
    return out;
}

std::vector<const NativeAssetObject*> collect_ui_hover_comps(const std::vector<UiHitEntry>& ui_hits,
                                                             float gx, float gy) {
    std::vector<const NativeAssetObject*> out;
    const NativeAssetObject* hit_go = nullptr;
    for (auto it = ui_hits.rbegin(); it != ui_hits.rend(); ++it) {
        if (it->is_scroll_rect) continue;
        const auto& rc = it->rect;
        if (gx < rc.x || gx > rc.x + rc.width || gy < rc.y || gy > rc.y + rc.height) {
            continue;
        }
        hit_go = it->owner_go ? it->owner_go : (it->comp ? it->comp->owner_go : nullptr);
        if (!hit_go && it->comp) {
            out.push_back(it->comp);
            return out;
        }
        break;
    }
    if (!hit_go) return out;
    bool ignore_higher = false;
    const NativeAssetObject* cur = hit_go;
    for (int depth = 0; cur && depth < 32; ++depth) {
        if (!is_node_raycast_interactable(cur, ignore_higher)) break;
        for (const auto* c : cur->components) {
            if (is_primary_selectable_comp(c) || is_hover_handler_comp(c)) {
                if (std::find(out.begin(), out.end(), c) == out.end()) {
                    out.push_back(c);
                }
            }
        }
        cur = (cur->transform && cur->transform->parent) ? cur->transform->parent->owner_go
                                                         : nullptr;
    }
    return out;
}

const NativeAssetObject* resolve_ui_scroll_target(const std::vector<UiHitEntry>& ui_hits, float gx,
                                                  float gy) noexcept {
    for (auto it = ui_hits.rbegin(); it != ui_hits.rend(); ++it) {
        if (!it->is_scroll_rect || !it->comp) continue;
        const auto& rc = it->rect;
        if (gx >= rc.x && gx <= rc.x + rc.width && gy >= rc.y && gy <= rc.y + rc.height) {
            return it->comp;
        }
    }
    return nullptr;
}

std::vector<RootCanvasItem> collect_sorted_root_canvases(
    const std::vector<std::unique_ptr<NativeAssetObject>>& objects) {
    std::vector<RootCanvasItem> out;
    for (const auto& up : objects) {
        const auto* obj = up.get();
        if (!obj || obj->class_id != 223 || !obj->enabled || !obj->owner_go ||
            !obj->owner_go->active_self || obj->owner_go->is_prefab_template) {
            continue;
        }
        const auto* go = obj->owner_go;
        if (!go->transform || go->transform->class_id != 224) continue;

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
        int depth = 0;
        const auto* p = go->transform->parent;
        while (p && depth++ < 64) {
            if (p->owner_go) {
                if (!p->owner_go->active_self) {
                    parent_inactive = true;
                    break;
                }
                for (const auto* pc : p->owner_go->components) {
                    if (!pc) continue;
                    if (pc->class_id == 223) {
                        has_parent_canvas = true;
                    }
                    if (pc->class_id == 225 && pc->enabled && !ignore_higher) {
                        anc_has_cg = true;
                        anc_alpha = combine_canvas_group_alpha(anc_alpha, pc->canvas_alpha,
                                                               pc->canvas_ignore_parent_groups);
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
            }
            p = p->parent;
        }
        if (has_parent_canvas || parent_inactive) continue;

        const bool any_cg = has_cg || anc_has_cg;
        const bool any_touched_visible = (has_cg ? touched_visible : true) &&
                                         (anc_has_cg ? anc_touched_visible : true) &&
                                         (touched_visible || anc_touched_visible);
        if (any_cg && !any_touched_visible) continue;
        if (anc_alpha <= 0.01f) continue;

        float cam_depth = 0.0f;
        if (obj->canvas_world_camera) {
            cam_depth = obj->canvas_world_camera->cam_depth;
        } else if (obj->canvas_render_mode == 0) {
            cam_depth = 1.0e6f;
        }
        const float sort_depth =
            (obj->canvas_render_mode == 1) ? obj->canvas_plane_distance
                                           : go->transform->local_position.z;
        out.push_back(RootCanvasItem{obj, go, cam_depth, obj->canvas_sorting_layer_id,
                                     obj->canvas_sorting_order, obj->canvas_render_mode, sort_depth,
                                     anc_alpha, anc_interact, anc_blocks});
    }
    std::stable_sort(out.begin(), out.end(), [](const RootCanvasItem& a, const RootCanvasItem& b) {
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
    return out;
}

float compute_canvas_scale_factor(const NativeAssetObject* canvas_go, float vw, float vh) noexcept {
    float ui_scale = vh / 1080.0f;
    if (canvas_go) {
        for (const auto* c : canvas_go->components) {
            if (c && c->class_id == 114 && c->enabled && c->canvas_scale_mode == 1 &&
                c->canvas_ref_resolution.x > 1.0f && c->canvas_ref_resolution.y > 1.0f) {
                const float rw = vw / c->canvas_ref_resolution.x;
                const float rh = vh / c->canvas_ref_resolution.y;
                if (c->canvas_screen_match_mode == 1) {
                    // CanvasScaler.ScreenMatchMode.Expand
                    ui_scale = std::min(rw, rh);
                } else if (c->canvas_screen_match_mode == 2) {
                    // CanvasScaler.ScreenMatchMode.Shrink
                    ui_scale = std::max(rw, rh);
                } else {
                    // CanvasScaler.ScreenMatchMode.MatchWidthOrHeight
                    const float log_w = std::log2(std::max(1e-4f, rw));
                    const float log_h = std::log2(std::max(1e-4f, rh));
                    const float m = std::clamp(c->canvas_match_wh, 0.0f, 1.0f);
                    ui_scale = std::pow(2.0f, log_w * (1.0f - m) + log_h * m);
                }
                break;
            }
        }
    }
    return std::max(0.1f, ui_scale);
}

AspectFitPresentation compute_aspect_fit_presentation(uint32_t phys_w, uint32_t phys_h,
                                                      uint32_t ref_w, uint32_t ref_h,
                                                      uint32_t max_rt_dim) noexcept {
    const uint32_t pw = std::max<uint32_t>(1u, phys_w);
    const uint32_t ph = std::max<uint32_t>(1u, phys_h);
    const uint32_t rw = std::max<uint32_t>(1u, ref_w);
    const uint32_t rh = std::max<uint32_t>(1u, ref_h);
    const uint32_t cap = std::max<uint32_t>(64u, max_rt_dim);

    const double ref_aspect = static_cast<double>(rw) / static_cast<double>(rh);
    const double phys_aspect = static_cast<double>(pw) / static_cast<double>(ph);

    uint32_t fit_w = pw;
    uint32_t fit_h = ph;
    float ox = 0.0f;
    float oy = 0.0f;
    bool letterboxed = false;

    if (std::fabs(ref_aspect - phys_aspect) > 1e-3) {
        if (ref_aspect > phys_aspect) {
            fit_w = pw;
            fit_h = std::clamp<uint32_t>(
                static_cast<uint32_t>(std::llround(static_cast<double>(pw) / ref_aspect)), 1u, ph);
            oy = std::floor(static_cast<float>(ph - fit_h) * 0.5f);
            letterboxed = (fit_h < ph);
        } else {
            fit_h = ph;
            fit_w = std::clamp<uint32_t>(
                static_cast<uint32_t>(std::llround(static_cast<double>(ph) * ref_aspect)), 1u, pw);
            ox = std::floor(static_cast<float>(pw - fit_w) * 0.5f);
            letterboxed = (fit_w < pw);
        }
    }

    uint32_t rt_w = fit_w;
    uint32_t rt_h = fit_h;
    if (rt_w > cap || rt_h > cap) {
        if (ref_aspect >= 1.0) {
            rt_w = cap;
            rt_h = std::clamp<uint32_t>(
                static_cast<uint32_t>(std::llround(static_cast<double>(cap) / ref_aspect)), 1u,
                cap);
        } else {
            rt_h = cap;
            rt_w = std::clamp<uint32_t>(
                static_cast<uint32_t>(std::llround(static_cast<double>(cap) * ref_aspect)), 1u,
                cap);
        }
    }

    AspectFitPresentation out{};
    out.render_width = rt_w;
    out.render_height = rt_h;
    out.present_rect = Rect{ox, oy, static_cast<float>(fit_w), static_cast<float>(fit_h)};
    out.letterboxed = letterboxed;
    return out;
}

void compute_aspect_fit_window_size(int32_t req_w, int32_t req_h, int32_t max_w, int32_t max_h,
                                    int32_t& out_w, int32_t& out_h) noexcept {
    const int32_t rw = std::max<int32_t>(320, req_w);
    const int32_t rh = std::max<int32_t>(240, req_h);
    if (max_w <= 0 || max_h <= 0 || (rw <= max_w && rh <= max_h)) {
        out_w = rw;
        out_h = rh;
        return;
    }
    const double sx = static_cast<double>(max_w) / static_cast<double>(rw);
    const double sy = static_cast<double>(max_h) / static_cast<double>(rh);
    const double s = std::min(sx, sy);
    out_w = std::clamp<int32_t>(
        static_cast<int32_t>(std::llround(static_cast<double>(rw) * s)), 320, std::max(320, max_w));
    out_h = std::clamp<int32_t>(
        static_cast<int32_t>(std::llround(static_cast<double>(rh) * s)), 240, std::max(240, max_h));
}

bool map_physical_to_canvas_point(const AspectFitPresentation& pres, float phys_x, float phys_y,
                                  float& out_gx, float& out_gy) noexcept {
    const float pw = std::max(1.0f, pres.present_rect.width);
    const float ph = std::max(1.0f, pres.present_rect.height);
    const float rx = phys_x - pres.present_rect.x;
    const float ry = phys_y - pres.present_rect.y;
    const bool inside = (rx >= 0.0f && rx <= pw && ry >= 0.0f && ry <= ph);
    const float sx = static_cast<float>(std::max<uint32_t>(1u, pres.render_width)) / pw;
    const float sy = static_cast<float>(std::max<uint32_t>(1u, pres.render_height)) / ph;
    out_gx = std::clamp(rx, 0.0f, pw) * sx;
    out_gy = std::clamp(ry, 0.0f, ph) * sy;
    return inside;
}

float compute_canvas_ref_ppu(const NativeAssetObject* canvas_go) noexcept {
    if (canvas_go) {
        for (const auto* c : canvas_go->components) {
            if (c && c->class_id == 223 && c->canvas_ref_ppu_set &&
                c->canvas_ref_pixels_per_unit > 0.0f) {
                return c->canvas_ref_pixels_per_unit;
            }
        }
        for (const auto* c : canvas_go->components) {
            if (c && c->class_id == 114 && c->enabled && c->canvas_ref_pixels_per_unit > 0.0f) {
                return c->canvas_ref_pixels_per_unit;
            }
        }
    }
    return 100.0f;
}

Vec2 compute_image_preferred_size(const NativeAssetObject* sprite, float ref_ppu,
                                  float ui_scale) noexcept {
    if (!sprite || sprite->class_id != 213 || sprite->sprite_rect.width <= 0.5f ||
        sprite->sprite_rect.height <= 0.5f) {
        return Vec2{0.0f, 0.0f};
    }
    const float sp_ppu =
        (sprite->sprite_pixels_to_units > 0.0f) ? sprite->sprite_pixels_to_units : 100.0f;
    const float eff_ref = (ref_ppu > 0.0f) ? ref_ppu : 100.0f;
    const float factor = (eff_ref / sp_ppu) * ui_scale;
    return Vec2{sprite->sprite_rect.width * factor, sprite->sprite_rect.height * factor};
}

Rect compute_rect_transform_scaled(const NativeAssetObject* tr, const Rect& parent_rect, float sx,
                                   float sy) noexcept {
    UiRectInput ri{};
    ri.anchor_min = tr->anchor_min;
    ri.anchor_max = tr->anchor_max;
    ri.anchored_position = {tr->anchored_position.x * sx, tr->anchored_position.y * sy};
    ri.size_delta = {tr->size_delta.x * sx, tr->size_delta.y * sy};
    ri.pivot = tr->pivot;
    return solve_rect_transform(parent_rect, ri);
}

UiTransformScaleResult apply_ui_rect_local_scale(const Rect& unscaled_rect, const Rect& parent_rect,
                                                 const Vec2& pivot, const Vec3& local_scale,
                                                 bool parent_flip_x, bool parent_flip_y) noexcept {
    Rect rect = unscaled_rect;
    const bool neg_x = local_scale.x < 0.0f;
    const bool neg_y = local_scale.y < 0.0f;
    if (std::fabs(local_scale.x - 1.0f) > 1e-3f || std::fabs(local_scale.y - 1.0f) > 1e-3f) {
        const float sx = std::fabs(local_scale.x);
        const float sy = std::fabs(local_scale.y);
        const float px = rect.x + rect.width * pivot.x;
        const float py = rect.y + rect.height * (1.0f - pivot.y);
        rect.width *= sx;
        rect.height *= sy;
        rect.x = px - rect.width * (neg_x ? (1.0f - pivot.x) : pivot.x);
        rect.y = py - rect.height * (neg_y ? pivot.y : (1.0f - pivot.y));
    }
    if (parent_flip_x) {
        rect.x = parent_rect.x + parent_rect.width - (rect.x - parent_rect.x + rect.width);
    }
    if (parent_flip_y) {
        rect.y = parent_rect.y + parent_rect.height - (rect.y - parent_rect.y + rect.height);
    }
    return UiTransformScaleResult{rect, parent_flip_x != neg_x, parent_flip_y != neg_y};
}

Rect apply_ui_uv_flip(const Rect& uv, bool flip_x, bool flip_y) noexcept {
    Rect out = uv;
    if (flip_x) {
        out.x += out.width;
        out.width = -out.width;
    }
    if (flip_y) {
        out.y += out.height;
        out.height = -out.height;
    }
    return out;
}

LayoutElementSpec get_game_object_layout_element(const NativeAssetObject* go) noexcept {
    if (!go) return {};
    for (const auto* c : go->components) {
        if (c && c->enabled && c->layout_elem.has_element) {
            return c->layout_elem;
        }
    }
    return {};
}

} // namespace proscenia
