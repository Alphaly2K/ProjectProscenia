#include "proscenia/engine/tmp_sdf_font.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "proscenia/assets/asset_database.hpp"
#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/core/log.hpp"

namespace proscenia {

namespace fs = std::filesystem;

TmpSdfFont::~TmpSdfFont() {
#if !defined(_WIN32)
    if (mmap_base && mmap_len > 0u) {
        ::munmap(mmap_base, mmap_len);
    }
#else
    (void)mmap_base;
    (void)mmap_len;
#endif
}

float TmpSdfFont::sample_bilinear(float fx, float fy) const noexcept {
    if (!atlas_data || atlas_w <= 0 || atlas_h <= 0) return 0.0f;
    const float cx = std::clamp(fx, 0.0f, static_cast<float>(atlas_w - 1));
    const float cy = std::clamp(fy, 0.0f, static_cast<float>(atlas_h - 1));
    const int32_t x0 = static_cast<int32_t>(cx);
    const int32_t y0 = static_cast<int32_t>(cy);
    const int32_t x1 = std::min(x0 + 1, atlas_w - 1);
    const int32_t y1 = std::min(y0 + 1, atlas_h - 1);
    const float tx = cx - static_cast<float>(x0);
    const float ty = cy - static_cast<float>(y0);
    const size_t stride = static_cast<size_t>(atlas_w);
    const float p00 =
        static_cast<float>(atlas_data[static_cast<size_t>(y0) * stride + static_cast<size_t>(x0)]);
    const float p10 =
        static_cast<float>(atlas_data[static_cast<size_t>(y0) * stride + static_cast<size_t>(x1)]);
    const float p01 =
        static_cast<float>(atlas_data[static_cast<size_t>(y1) * stride + static_cast<size_t>(x0)]);
    const float p11 =
        static_cast<float>(atlas_data[static_cast<size_t>(y1) * stride + static_cast<size_t>(x1)]);
    const float top = p00 + (p10 - p00) * tx;
    const float bot = p01 + (p11 - p01) * tx;
    return (top + (bot - top) * ty) / 255.0f;
}

bool TmpSdfFont::decode_utf8(std::string_view utf8, std::u32string& out) const {
    out.clear();
    size_t i = 0;
    while (i < utf8.size()) {
        const uint8_t b0 = static_cast<uint8_t>(utf8[i]);
        char32_t cp = 0;
        size_t len = 1;
        if ((b0 & 0x80u) == 0u) {
            cp = b0;
        } else if ((b0 & 0xE0u) == 0xC0u && i + 1u < utf8.size()) {
            cp = (static_cast<char32_t>(b0 & 0x1Fu) << 6u) |
                 static_cast<char32_t>(static_cast<uint8_t>(utf8[i + 1u]) & 0x3Fu);
            len = 2;
        } else if ((b0 & 0xF0u) == 0xE0u && i + 2u < utf8.size()) {
            cp = (static_cast<char32_t>(b0 & 0x0Fu) << 12u) |
                 (static_cast<char32_t>(static_cast<uint8_t>(utf8[i + 1u]) & 0x3Fu) << 6u) |
                 static_cast<char32_t>(static_cast<uint8_t>(utf8[i + 2u]) & 0x3Fu);
            len = 3;
        } else if ((b0 & 0xF8u) == 0xF0u && i + 3u < utf8.size()) {
            cp = (static_cast<char32_t>(b0 & 0x07u) << 18u) |
                 (static_cast<char32_t>(static_cast<uint8_t>(utf8[i + 1u]) & 0x3Fu) << 12u) |
                 (static_cast<char32_t>(static_cast<uint8_t>(utf8[i + 2u]) & 0x3Fu) << 6u) |
                 static_cast<char32_t>(static_cast<uint8_t>(utf8[i + 3u]) & 0x3Fu);
            len = 4;
        } else {
            ++i;
            continue;
        }
        i += len;
        if (cp == U'\r') continue;
        if (cp != U'\n' && cp != U' ' && cp != U'\t' && !char_to_glyph.contains(cp)) {
            return false;
        }
        out.push_back(cp);
    }
    return !out.empty();
}

float TmpSdfFont::char_advance(char32_t cp, float scale) const noexcept {
    if (cp == U'\t') return pt_size * 1.1f * scale;
    auto it = char_to_glyph.find(cp);
    if (it == char_to_glyph.end()) {
        return (cp == U' ') ? (pt_size * 0.28f * scale) : 0.0f;
    }
    auto git = glyphs.find(it->second);
    return (git != glyphs.end()) ? (git->second.adv * scale) : 0.0f;
}

bool TmpSdfFont::layout_lines(const std::u32string& text, float scale, float avail_w,
                              std::vector<std::u32string>& lines,
                              std::vector<float>& line_ws) const {
    lines.clear();
    line_ws.clear();
    std::u32string cur;
    float cur_w = 0.0f;
    for (char32_t cp : text) {
        if (cp == U'\n') {
            lines.push_back(std::move(cur));
            line_ws.push_back(cur_w);
            cur.clear();
            cur_w = 0.0f;
            continue;
        }
        const float adv = char_advance(cp, scale);
        if (!cur.empty() && cur_w + adv > avail_w + 0.5f && avail_w > pt_size * scale) {
            lines.push_back(std::move(cur));
            line_ws.push_back(cur_w);
            cur.clear();
            cur_w = 0.0f;
            if (cp == U' ') continue;
        }
        cur.push_back(cp);
        cur_w += adv;
    }
    lines.push_back(std::move(cur));
    line_ws.push_back(cur_w);
    return true;
}

bool TmpSdfFont::measure(std::string_view utf8, float px_size, float max_w, Vec2& out) const {
    std::u32string u32;
    if (!atlas_data || !decode_utf8(utf8, u32)) return false;
    const float cur_px = std::clamp(px_size, 10.0f, 160.0f);
    const float sc = cur_px / std::max(1.0f, pt_size);
    const float lim_w = (max_w > 16.0f) ? max_w : 2048.0f;
    std::vector<std::u32string> lines;
    std::vector<float> line_ws;
    layout_lines(u32, sc, lim_w, lines, line_ws);
    float max_lw = 1.0f;
    for (float lw : line_ws) max_lw = std::max(max_lw, lw);
    const float lh = std::max(line_height, pt_size * 1.15f) * sc;
    out = Vec2{
        std::ceil(max_lw + 8.0f),
        std::ceil(std::max<float>(lh, static_cast<float>(lines.size()) * lh) + 8.0f),
    };
    return true;
}

bool TmpSdfFont::rasterize_rgba8(std::string_view utf8, float px_size, uint32_t max_w,
                                 uint32_t max_h, int32_t horiz_align,
                                 std::vector<uint8_t>& out_pixels, uint32_t& out_w, uint32_t& out_h,
                                 const std::vector<uint8_t>* char_alpha,
                                 const std::vector<uint8_t>* char_rgb) const {
    std::u32string u32;
    if (!atlas_data || !decode_utf8(utf8, u32)) return false;
    const bool use_char_alpha = (char_alpha && char_alpha->size() == u32.size());
    const bool use_char_rgb = (char_rgb && char_rgb->size() == u32.size() * 3u);
    constexpr float kPad = 4.0f;
    const float box_w = static_cast<float>(std::max<uint32_t>(16u, max_w));
    const float box_h = static_cast<float>(std::max<uint32_t>(16u, max_h));
    const float avail_w = std::max(8.0f, box_w - kPad * 2.0f);
    const float avail_h = std::max(8.0f, box_h - kPad * 2.0f);

    struct GlyphRgba {
        uint8_t r = 255u;
        uint8_t g = 255u;
        uint8_t b = 255u;
        uint8_t a = 255u;
    };

    auto layout_with_style = [&](float scale, float lim_w, std::vector<std::u32string>& out_lines,
                                 std::vector<float>& out_ws,
                                 std::vector<std::vector<GlyphRgba>>& out_styles) {
        out_lines.clear();
        out_ws.clear();
        out_styles.clear();
        std::u32string cur;
        std::vector<GlyphRgba> cur_s;
        float cur_w = 0.0f;
        for (size_t idx = 0; idx < u32.size(); ++idx) {
            const char32_t cp = u32[idx];
            GlyphRgba gs{};
            gs.a = use_char_alpha ? (*char_alpha)[idx] : 255u;
            if (use_char_rgb) {
                gs.r = (*char_rgb)[idx * 3u + 0u];
                gs.g = (*char_rgb)[idx * 3u + 1u];
                gs.b = (*char_rgb)[idx * 3u + 2u];
            }
            if (cp == U'\n') {
                out_lines.push_back(std::move(cur));
                out_ws.push_back(cur_w);
                out_styles.push_back(std::move(cur_s));
                cur.clear();
                cur_s.clear();
                cur_w = 0.0f;
                continue;
            }
            const float adv = char_advance(cp, scale);
            if (!cur.empty() && cur_w + adv > lim_w + 0.5f && lim_w > pt_size * scale) {
                out_lines.push_back(std::move(cur));
                out_ws.push_back(cur_w);
                out_styles.push_back(std::move(cur_s));
                cur.clear();
                cur_s.clear();
                cur_w = 0.0f;
                if (cp == U' ') continue;
            }
            cur.push_back(cp);
            cur_s.push_back(gs);
            cur_w += adv;
        }
        out_lines.push_back(std::move(cur));
        out_ws.push_back(cur_w);
        out_styles.push_back(std::move(cur_s));
    };

    float cur_px = std::clamp(px_size, 10.0f, 160.0f);
    float sc = cur_px / std::max(1.0f, pt_size);
    float lh = std::max(line_height, pt_size * 1.15f) * sc;
    std::vector<std::u32string> lines;
    std::vector<float> line_ws;
    std::vector<std::vector<GlyphRgba>> line_styles;
    for (int attempt = 0; attempt < 12; ++attempt) {
        sc = cur_px / std::max(1.0f, pt_size);
        lh = std::max(line_height, pt_size * 1.15f) * sc;
        layout_with_style(sc, avail_w, lines, line_ws, line_styles);
        float max_lw = 0.0f;
        for (float lw : line_ws) max_lw = std::max(max_lw, lw);
        const float total_h = static_cast<float>(lines.size()) * lh;
        if ((max_lw <= avail_w + 0.5f && total_h <= avail_h + 0.5f) || cur_px <= 10.5f) {
            break;
        }
        cur_px = std::max(10.0f, cur_px * 0.88f);
    }
    float max_lw = 1.0f;
    for (float lw : line_ws) max_lw = std::max(max_lw, lw);
    const float total_h = std::max(lh, static_cast<float>(lines.size()) * lh);
    const uint32_t w =
        static_cast<uint32_t>(std::clamp<float>(std::ceil(max_lw + kPad * 2.0f), 8.0f, box_w));
    const uint32_t h =
        static_cast<uint32_t>(std::clamp<float>(std::ceil(total_h + kPad * 2.0f), 8.0f, box_h));
    out_w = w;
    out_h = h;
    out_pixels.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0u);
    // Keep transparent texels white RGB=(255,255,255,0) so bilinear filtering never pulls black
    // fringes into straight-alpha glyph edges.
    for (size_t i = 0; i < out_pixels.size(); i += 4u) {
        out_pixels[i + 0] = 255u;
        out_pixels[i + 1] = 255u;
        out_pixels[i + 2] = 255u;
    }

    const float pad_px = static_cast<float>(atlas_pad) * sc;
    const float aa = std::clamp(0.45f / std::max(1.0f, pad_px), 0.03f, 0.16f);
    const float edge_lo = 0.5f - aa;
    const float edge_hi = 0.5f + aa;
    const float asc_scaled = ascent * sc;
    const float inner_w = static_cast<float>(w) - kPad * 2.0f;

    for (size_t li = 0; li < lines.size(); ++li) {
        float pen_x = kPad;
        if (horiz_align == 1) {
            pen_x += std::max(0.0f, (inner_w - line_ws[li]) * 0.5f);
        } else if (horiz_align == 2) {
            pen_x += std::max(0.0f, inner_w - line_ws[li]);
        }
        const float baseline_y = kPad + static_cast<float>(li) * lh + asc_scaled;
        for (size_t ci = 0; ci < lines[li].size(); ++ci) {
            const char32_t cp = lines[li][ci];
            const GlyphRgba gs = line_styles[li][ci];
            if (gs.a == 0u) {
                pen_x += char_advance(cp, sc);
                continue;
            }
            auto cit = char_to_glyph.find(cp);
            if (cit != char_to_glyph.end()) {
                if (auto git = glyphs.find(cit->second); git != glyphs.end()) {
                    const auto& g = git->second;
                    if (g.rw > 0 && g.rh > 0) {
                        const float gx0 = pen_x + g.bx * sc - pad_px;
                        const float gy0 = baseline_y - g.by * sc - pad_px;
                        const float gw = g.w * sc + pad_px * 2.0f;
                        const float gh = g.h * sc + pad_px * 2.0f;
                        const int32_t ix0 =
                            std::max<int32_t>(0, static_cast<int32_t>(std::floor(gx0)));
                        const int32_t iy0 =
                            std::max<int32_t>(0, static_cast<int32_t>(std::floor(gy0)));
                        const int32_t ix1 = std::min<int32_t>(
                            static_cast<int32_t>(w), static_cast<int32_t>(std::ceil(gx0 + gw)));
                        const int32_t iy1 = std::min<int32_t>(
                            static_cast<int32_t>(h), static_cast<int32_t>(std::ceil(gy0 + gh)));
                        const float u_min = static_cast<float>(g.rx - atlas_pad);
                        const float v_max = static_cast<float>(g.ry + g.rh + atlas_pad);
                        const float span_u = static_cast<float>(g.rw + atlas_pad * 2);
                        const float span_v = static_cast<float>(g.rh + atlas_pad * 2);
                        for (int32_t py = iy0; py < iy1; ++py) {
                            const float vt =
                                (static_cast<float>(py) + 0.5f - gy0) / std::max(0.01f, gh);
                            const float sy = v_max - vt * span_v;
                            for (int32_t px = ix0; px < ix1; ++px) {
                                const float ut =
                                    (static_cast<float>(px) + 0.5f - gx0) / std::max(0.01f, gw);
                                const float sx = u_min + ut * span_u;
                                const float d = sample_bilinear(sx, sy);
                                float t = std::clamp((d - edge_lo) / (edge_hi - edge_lo), 0.0f, 1.0f);
                                t = t * t * (3.0f - 2.0f * t);
                                const uint8_t a = static_cast<uint8_t>(
                                    std::round(t * static_cast<float>(gs.a)));
                                const size_t o =
                                    (static_cast<size_t>(py) * static_cast<size_t>(w) +
                                     static_cast<size_t>(px)) *
                                    4u;
                                if (a == 0u) {
                                    // Keep transparent halo tinted to glyph RGB in multi-color mode
                                    // so bilinear filtering does not pull white fringes into colored edges.
                                    if (use_char_rgb && out_pixels[o + 3] == 0u &&
                                        d > edge_lo - 0.15f) {
                                        out_pixels[o + 0] = gs.r;
                                        out_pixels[o + 1] = gs.g;
                                        out_pixels[o + 2] = gs.b;
                                    }
                                    continue;
                                }
                                if (a >= out_pixels[o + 3]) {
                                    out_pixels[o + 0] = gs.r;
                                    out_pixels[o + 1] = gs.g;
                                    out_pixels[o + 2] = gs.b;
                                    out_pixels[o + 3] = a;
                                }
                            }
                        }
                    }
                }
            }
            pen_x += char_advance(cp, sc);
        }
    }
    return true;
}

std::unique_ptr<TmpSdfFont> try_load_tmp_sdf_font(AssetDatabase& assets,
                                                  const std::string& file_key, int64_t path_id) {
    if (file_key.empty() || path_id == 0) return nullptr;
    auto sf_r = assets.load_file(file_key);
    if (!sf_r) return nullptr;
    const auto* sf = sf_r.value();
    auto ref_r = assets.find_object(*sf, path_id);
    if (!ref_r || !ref_r.value().object || ref_r.value().object->class_id != 114) return nullptr;
    const auto payload = ref_r.value().payload;
    if (payload.size() < 200u) return nullptr;

    auto read_u32 = [&](size_t o) -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, payload.data() + o, 4);
        return v;
    };
    auto read_i32 = [&](size_t o) -> int32_t {
        int32_t v = 0;
        std::memcpy(&v, payload.data() + o, 4);
        return v;
    };
    auto read_i64 = [&](size_t o) -> int64_t {
        int64_t v = 0;
        std::memcpy(&v, payload.data() + o, 8);
        return v;
    };
    auto read_f32 = [&](size_t o) -> float {
        float v = 0.0f;
        std::memcpy(&v, payload.data() + o, 4);
        return v;
    };

    const uint32_t name_len = read_u32(28u);
    if (name_len > 256u || 32u + ((name_len + 3u) & ~3u) + 80u > payload.size()) return nullptr;
    auto font = std::make_unique<TmpSdfFont>();
    font->name.assign(reinterpret_cast<const char*>(payload.data() + 32u), name_len);
    size_t r = 32u + ((name_len + 3u) & ~3u);
    const uint32_t ver_len = read_u32(r);
    if (ver_len > 32u || r + 4u + ((ver_len + 3u) & ~3u) + 80u > payload.size()) return nullptr;
    const std::string_view ver(reinterpret_cast<const char*>(payload.data() + r + 4u), ver_len);
    if (!ver.starts_with("1.1.")) return nullptr;
    r += 4u + ((ver_len + 3u) & ~3u) + 4u; // skip m_FaceIndex

    const uint32_t fam_len = read_u32(r);
    if (fam_len > 256u || r + 4u + ((fam_len + 3u) & ~3u) + 64u > payload.size()) return nullptr;
    font->family.assign(reinterpret_cast<const char*>(payload.data() + r + 4u), fam_len);
    r += 4u + ((fam_len + 3u) & ~3u);
    const uint32_t sty_len = read_u32(r);
    if (sty_len > 128u || r + 4u + ((sty_len + 3u) & ~3u) + 56u > payload.size()) return nullptr;
    r += 4u + ((sty_len + 3u) & ~3u);
    font->pt_size = read_f32(r);
    r += 4u;
    r += 8u; // scale, unitsPerEM
    font->line_height = read_f32(r);
    r += 4u;
    font->ascent = read_f32(r);

    // Locate m_AtlasTextures[0] + trailing (m_AtlasWidth, m_AtlasHeight, m_AtlasPadding) marker.
    size_t ti = 0;
    int32_t tex_fid = 0;
    int64_t tex_pid = 0;
    for (size_t off = r; off + 44u <= payload.size(); off += 4u) {
        if (read_u32(off) != 1u) continue;
        const int32_t fid = read_i32(off + 4u);
        const int64_t pid = read_i64(off + 8u);
        if (fid < 0 || fid > 16 || pid <= 0) continue;
        const int32_t aw = read_i32(off + 32u);
        const int32_t ah = read_i32(off + 36u);
        const int32_t pad = read_i32(off + 40u);
        if (read_u32(off + 16u) == 0u && read_u32(off + 20u) == 0u && aw >= 256 && aw <= 16384 &&
            ah >= 256 && ah <= 16384 && (aw & (aw - 1)) == 0 && (ah & (ah - 1)) == 0 && pad >= 1 &&
            pad <= 64) {
            ti = off + 4u;
            tex_fid = fid;
            tex_pid = pid;
            font->atlas_w = aw;
            font->atlas_h = ah;
            font->atlas_pad = pad;
            break;
        }
    }
    if (ti == 0u || tex_pid <= 0) return nullptr;

    // Walk backwards across m_CharacterTable (16B) and m_GlyphTable (52B), verifying counts.
    size_t ct_pos = ti - 4u;
    size_t chars_walked = 0;
    while (ct_pos >= 16u) {
        const uint32_t et = read_u32(ct_pos - 16u);
        const uint32_t uni = read_u32(ct_pos - 12u);
        const float sc = read_f32(ct_pos - 4u);
        if (et == 1u && uni <= 0x10FFFFu && sc >= 0.1f && sc <= 10.0f) {
            ct_pos -= 16u;
            ++chars_walked;
        } else {
            break;
        }
    }
    if (chars_walked == 0u || ct_pos < 4u || read_u32(ct_pos - 4u) != chars_walked) {
        return nullptr;
    }
    size_t gt_pos = ct_pos - 4u;
    size_t glyphs_walked = 0;
    while (gt_pos >= 52u) {
        const float w = read_f32(gt_pos - 48u);
        const float h = read_f32(gt_pos - 44u);
        const int32_t rw = read_i32(gt_pos - 20u);
        const int32_t rh = read_i32(gt_pos - 16u);
        const float sc = read_f32(gt_pos - 12u);
        const int32_t aidx = read_i32(gt_pos - 8u);
        if (w >= 0.0f && w < 2000.0f && h >= 0.0f && h < 2000.0f && rw >= 0 && rw < 2000 &&
            rh >= 0 && rh < 2000 && sc >= 0.1f && sc <= 10.0f && aidx >= 0 && aidx < 16) {
            gt_pos -= 52u;
            ++glyphs_walked;
        } else {
            break;
        }
    }
    if (glyphs_walked == 0u || gt_pos < 4u || read_u32(gt_pos - 4u) != glyphs_walked) {
        return nullptr;
    }

    // Resolve and map the Alpha8 atlas Texture2D.
    auto tex_ref = assets.resolve_pptr(*sf, PPtr{tex_fid, tex_pid});
    if (!tex_ref || !tex_ref.value().file || !tex_ref.value().object ||
        tex_ref.value().object->class_id != 28) {
        return nullptr;
    }
    auto tmeta_r = decode_texture2d_meta(tex_ref.value().payload,
                                         tex_ref.value().file->file.unity_version,
                                         tex_ref.value().file->file.header.big_endian);
    if (!tmeta_r || tmeta_r.value().texture_format != 1 || tmeta_r.value().width != font->atlas_w ||
        tmeta_r.value().height != font->atlas_h) {
        return nullptr;
    }
    const auto& tm = tmeta_r.value();
    const size_t need_bytes =
        static_cast<size_t>(font->atlas_w) * static_cast<size_t>(font->atlas_h);
    if (!tm.stream_data.path.empty() && tm.stream_data.size >= need_bytes) {
        const fs::path res_path = fs::path(assets.data_dir()) / tm.stream_data.path;
#if !defined(_WIN32)
        const int fd = ::open(res_path.c_str(), O_RDONLY);
        if (fd < 0) return nullptr;
        struct stat st{};
        if (::fstat(fd, &st) != 0 ||
            static_cast<uint64_t>(st.st_size) < tm.stream_data.offset + need_bytes) {
            ::close(fd);
            return nullptr;
        }
        void* mapped =
            ::mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
        ::close(fd);
        if (mapped == MAP_FAILED) return nullptr;
        font->mmap_base = mapped;
        font->mmap_len = static_cast<size_t>(st.st_size);
        font->atlas_data = static_cast<const uint8_t*>(mapped) + tm.stream_data.offset;
#else
        std::ifstream ifs(res_path, std::ios::binary);
        if (!ifs) return nullptr;
        ifs.seekg(static_cast<std::streamoff>(tm.stream_data.offset));
        font->inline_atlas.resize(need_bytes);
        if (!ifs.read(reinterpret_cast<char*>(font->inline_atlas.data()),
                      static_cast<std::streamsize>(need_bytes))) {
            return nullptr;
        }
        font->atlas_data = font->inline_atlas.data();
#endif
    } else if (tm.image_data_size >= need_bytes &&
               tm.image_data_offset + need_bytes <= tex_ref.value().payload.size()) {
        font->inline_atlas.assign(
            tex_ref.value().payload.data() + tm.image_data_offset,
            tex_ref.value().payload.data() + tm.image_data_offset + need_bytes);
        font->atlas_data = font->inline_atlas.data();
    } else {
        return nullptr;
    }

    font->glyphs.reserve(glyphs_walked);
    for (size_t i = 0; i < glyphs_walked; ++i) {
        const size_t q = gt_pos + i * 52u;
        const uint32_t idx = read_u32(q);
        TmpGlyph g{};
        g.w = read_f32(q + 4u);
        g.h = read_f32(q + 8u);
        g.bx = read_f32(q + 12u);
        g.by = read_f32(q + 16u);
        g.adv = read_f32(q + 20u);
        g.rx = read_i32(q + 24u);
        g.ry = read_i32(q + 28u);
        g.rw = read_i32(q + 32u);
        g.rh = read_i32(q + 36u);
        g.scale = read_f32(q + 40u);
        font->glyphs.emplace(idx, g);
    }
    font->char_to_glyph.reserve(chars_walked);
    for (size_t i = 0; i < chars_walked; ++i) {
        const size_t q = ct_pos + i * 16u;
        const uint32_t uni = read_u32(q + 4u);
        const uint32_t gidx = read_u32(q + 8u);
        if (uni > 0u) {
            font->char_to_glyph.emplace(static_cast<char32_t>(uni), gidx);
        }
    }
    log_message(LogLevel::Info, "[FONT] loaded TMP SDF \"" + font->name + "\" (" +
                                    std::to_string(glyphs_walked) + " glyphs, " +
                                    std::to_string(font->atlas_w) + "x" +
                                    std::to_string(font->atlas_h) + " pad=" +
                                    std::to_string(font->atlas_pad) + ")");
    return font;
}

} // namespace proscenia
