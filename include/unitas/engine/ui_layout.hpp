#pragma once

#include "unitas/core/math.hpp"
#include "unitas/render/render_backend.hpp"

#include <cstdint>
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
    float rotation_rad = 0.0f;
};

enum class LayoutGroupKind : uint8_t {
    None = 0,
    Horizontal = 1,
    Vertical = 2,
    Grid = 3,
};

struct LayoutGroupSpec {
    LayoutGroupKind kind = LayoutGroupKind::None;
    float padding_left = 0.0f;
    float padding_right = 0.0f;
    float padding_top = 0.0f;
    float padding_bottom = 0.0f;
    float spacing = 0.0f;        // Horizontal/Vertical spacing.
    Vec2 grid_spacing{0.0f, 0.0f};
    Vec2 cell_size{100.0f, 100.0f};
    int32_t child_alignment = 0; // Unity TextAnchor 0..8 (UpperLeft .. LowerRight).
    bool control_width = false;
    bool control_height = false;
    bool force_expand_width = true;
    bool force_expand_height = true;
    bool reverse_arrangement = false;
    int32_t constraint = 0; // 0=Flexible, 1=FixedColumnCount, 2=FixedRowCount.
    int32_t constraint_count = 2;
};

// Computes child pixel rectangles (top-left origin) for Unity UGUI Horizontal/Vertical/Grid
// layout groups. Basis: public Unity UGUI LayoutGroup positioning rules.
[[nodiscard]] std::vector<Rect> solve_layout_group_children(
    const Rect& container_rect, const LayoutGroupSpec& spec,
    const std::vector<Vec2>& child_sizes);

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
