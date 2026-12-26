#pragma once

#include "proscenia/engine/player_frame_renderer.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace proscenia {

class AssetDatabase;

// Thin Apple-only platform media adapter (CoreText text measurement/rasterization) so the SDL3
// player main loop remains pure cross-platform C++20. Image encode/decode uses cross-platform stb.
class PlatformMediaAdapter {
public:
    PlatformMediaAdapter();
    ~PlatformMediaAdapter();

    PlatformMediaAdapter(const PlatformMediaAdapter&) = delete;
    PlatformMediaAdapter& operator=(const PlatformMediaAdapter&) = delete;

    size_t load_embedded_fonts(AssetDatabase& assets);
    [[nodiscard]] size_t registered_font_key_count() const noexcept;
    [[nodiscard]] TextRasterizerOps make_text_ops() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace proscenia
