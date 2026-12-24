#pragma once

#include "proscenia/engine/player_frame_renderer.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace proscenia {

class AssetDatabase;

// Thin Apple-only platform media adapter (CoreText text measurement/rasterization, AppKit image
// decode, PNG screenshot output) so the SDL3 player main loop remains pure cross-platform C++20.
class PlatformMediaAdapter {
public:
    PlatformMediaAdapter();
    ~PlatformMediaAdapter();

    PlatformMediaAdapter(const PlatformMediaAdapter&) = delete;
    PlatformMediaAdapter& operator=(const PlatformMediaAdapter&) = delete;

    size_t load_embedded_fonts(AssetDatabase& assets);
    [[nodiscard]] size_t registered_font_key_count() const noexcept;
    [[nodiscard]] TextRasterizerOps make_text_ops() const;

    static int decode_image_rgba8(const uint8_t* raw_data, size_t raw_len, uint8_t* out_buf,
                                  int32_t out_len, int32_t stride, int32_t* out_w, int32_t* out_h);
    static bool save_rgba8_png(const std::string& path, uint32_t w, uint32_t h,
                               const std::vector<uint8_t>& rgba);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace proscenia
