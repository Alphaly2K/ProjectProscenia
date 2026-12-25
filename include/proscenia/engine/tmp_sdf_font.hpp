#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "proscenia/core/math.hpp"

namespace proscenia {

class AssetDatabase;

struct TmpGlyph {
    float w = 0.0f;
    float h = 0.0f;
    float bx = 0.0f;
    float by = 0.0f;
    float adv = 0.0f;
    int32_t rx = 0;
    int32_t ry = 0;
    int32_t rw = 0;
    int32_t rh = 0;
    float scale = 1.0f;
};

// Portable CPU parser and rasterizer for static TextMeshPro v1.1.0 Alpha8 SDF font assets.
// Shared across macOS/Android/headless targets so TMP glyph layout and AA match everywhere.
struct TmpSdfFont {
    std::string name;
    std::string family;
    float pt_size = 54.0f;
    float line_height = 64.0f;
    float ascent = 48.0f;
    int32_t atlas_w = 0;
    int32_t atlas_h = 0;
    int32_t atlas_pad = 7;
    std::unordered_map<uint32_t, TmpGlyph> glyphs;
    std::unordered_map<char32_t, uint32_t> char_to_glyph;
    void* mmap_base = nullptr;
    size_t mmap_len = 0;
    const uint8_t* atlas_data = nullptr;
    std::vector<uint8_t> inline_atlas;

    ~TmpSdfFont();

    float sample_bilinear(float fx, float fy) const noexcept;
    bool decode_utf8(std::string_view utf8, std::u32string& out) const;
    float char_advance(char32_t cp, float scale) const noexcept;
    bool layout_lines(const std::u32string& text, float scale, float avail_w,
                      std::vector<std::u32string>& lines, std::vector<float>& line_ws) const;
    bool measure(std::string_view utf8, float px_size, float max_w, Vec2& out) const;

    // horiz_align matches UiTextAlign::horiz (0=Left, 1=Center, 2=Right, 3=Justified).
    // Optional `char_alpha` provides per-codepoint opacity (0..255) for TMP <alpha=#XX> fades.
    // Optional `char_rgb` provides per-codepoint RGB (3 bytes per codepoint) for mixed <color> tags.
    bool rasterize_rgba8(std::string_view utf8, float px_size, uint32_t max_w, uint32_t max_h,
                         int32_t horiz_align, std::vector<uint8_t>& out_pixels, uint32_t& out_w,
                         uint32_t& out_h, const std::vector<uint8_t>* char_alpha = nullptr,
                         const std::vector<uint8_t>* char_rgb = nullptr) const;
};

// Loads a TMP_FontAsset (v1.1.x) static Alpha8 SDF atlas via SerializedFile + resS mmap/copy.
std::unique_ptr<TmpSdfFont> try_load_tmp_sdf_font(AssetDatabase& assets,
                                                  const std::string& file_key, int64_t path_id);

} // namespace proscenia
