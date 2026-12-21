#pragma once

#include "unitas/core/math.hpp"
#include "unitas/render/render_backend.hpp"

#include <vector>

namespace unitas {

struct UiRectInput {
    Vec2 anchor_min{0.5f, 0.5f};
    Vec2 anchor_max{0.5f, 0.5f};
    Vec2 anchored_position{0.0f, 0.0f};
    Vec2 size_delta{100.0f, 100.0f};
    Vec2 pivot{0.5f, 0.5f};
};

struct UiQuadItem {
    TextureHandle texture = kNullTextureHandle;
    Rect screen_rect;
    Rect uv{0.0f, 0.0f, 1.0f, 1.0f};
    Color tint{1.0f, 1.0f, 1.0f, 1.0f};
    float group_alpha = 1.0f;
};

// Solves a Unity-style RectTransform against its parent pixel rectangle.
// Output uses top-left origin suitable for RenderBackend::draw_quad (y increases downward).
// Basis: public Unity RectTransform anchor/pivot/sizeDelta specification.
[[nodiscard]] Rect solve_rect_transform(const Rect& parent_rect, const UiRectInput& input) noexcept;

// Converts a Unity bottom-left Sprite.rect (pixels) to top-down UV coordinates [0..1]
// matching textures decoded via AssetDatabase::decode_texture_rgba8.
[[nodiscard]] Rect sprite_rect_to_top_down_uv(const Rect& sprite_rect, uint32_t texture_width,
                                              uint32_t texture_height) noexcept;

// Computes effective alpha multiplying parent alpha unless ignore_parent_groups is true.
[[nodiscard]] float combine_canvas_group_alpha(float parent_alpha, float self_alpha,
                                               bool ignore_parent_groups) noexcept;

// Submits a flat ordered list of UI quads through the abstract RenderBackend.
void submit_ui_quads(RenderBackend& backend, const std::vector<UiQuadItem>& items);

} // namespace unitas
