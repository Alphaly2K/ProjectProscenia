#pragma once

#include "proscenia/engine/player_frame_renderer.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace proscenia {

class AssetDatabase;

// Cross-platform text layout and rasterization backend powered by FreeType 2 (with optional
// HarfBuzz OpenType shaping). Uses only plain font file paths for fallback discovery (zero
// Apple/Android/Win32 UI framework dependencies).
class FreeTypeTextRasterizer {
public:
    FreeTypeTextRasterizer();
    ~FreeTypeTextRasterizer();

    FreeTypeTextRasterizer(const FreeTypeTextRasterizer&) = delete;
    FreeTypeTextRasterizer& operator=(const FreeTypeTextRasterizer&) = delete;

    // Registers an embedded TTF/OTF/TTC font from raw bytes (copied and owned internally).
    // Returns true if FreeType loaded a Unicode face successfully.
    bool register_font_memory(std::string_view name, const uint8_t* data, size_t size);

    // Scans `assets.data_dir()` for Unity Font (class_id 128) assets and indexes
    // StreamingAssets/*font*.bundle files for lazy on-demand loading.
    size_t load_embedded_fonts(AssetDatabase& assets);

    [[nodiscard]] size_t registered_font_key_count() const noexcept;
    [[nodiscard]] size_t fallback_font_count() const noexcept;
    [[nodiscard]] TextRasterizerOps make_text_ops() const;

    [[nodiscard]] bool measure(const std::string& utf8, float px_size, float max_w,
                               const std::string& font_name, Vec2& out_size) const;

    [[nodiscard]] bool rasterize(const std::string& utf8, float px_size, uint32_t max_w,
                                 uint32_t max_h, int32_t horiz_align, const std::string& font_name,
                                 std::vector<uint8_t>& out_pixels, uint32_t& out_w, uint32_t& out_h,
                                 const std::vector<uint8_t>* char_alpha = nullptr,
                                 const std::vector<uint8_t>* char_rgba = nullptr,
                                 const std::vector<float>* char_size_px = nullptr) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace proscenia
