#include "unitas/engine/ui_layout.hpp"

#include <algorithm>

namespace unitas {

Rect solve_rect_transform(const Rect& parent_rect, const UiRectInput& input) noexcept {
    // Anchor coordinates are normalized [0..1] inside the parent rectangle (Unity Y-up).
    const float anchor_min_x = parent_rect.x + parent_rect.width * input.anchor_min.x;
    const float anchor_max_x = parent_rect.x + parent_rect.width * input.anchor_max.x;
    const float anchor_min_y = parent_rect.y + parent_rect.height * (1.0f - input.anchor_max.y);
    const float anchor_max_y = parent_rect.y + parent_rect.height * (1.0f - input.anchor_min.y);

    const float anchor_span_w = anchor_max_x - anchor_min_x;
    const float anchor_span_h = anchor_max_y - anchor_min_y;

    const float width = anchor_span_w + input.size_delta.x;
    const float height = anchor_span_h + input.size_delta.y;

    // Reference anchor point interpolated by pivot, shifted by anchoredPosition (Y inverted for screen space).
    const float ref_x = anchor_min_x + anchor_span_w * input.pivot.x + input.anchored_position.x;
    const float ref_y =
        anchor_max_y - anchor_span_h * input.pivot.y - input.anchored_position.y;

    const float x = ref_x - width * input.pivot.x;
    const float y = ref_y - height * (1.0f - input.pivot.y);
    return Rect{x, y, width, height};
}

Rect sprite_rect_to_top_down_uv(const Rect& sprite_rect, uint32_t texture_width,
                                uint32_t texture_height) noexcept {
    if (texture_width == 0u || texture_height == 0u) {
        return Rect{0.0f, 0.0f, 1.0f, 1.0f};
    }
    const float tw = static_cast<float>(texture_width);
    const float th = static_cast<float>(texture_height);
    const float u = sprite_rect.x / tw;
    const float w = sprite_rect.width / tw;
    const float v = 1.0f - (sprite_rect.y + sprite_rect.height) / th;
    const float h = sprite_rect.height / th;
    return Rect{u, v, w, h};
}

float combine_canvas_group_alpha(float parent_alpha, float self_alpha,
                                 bool ignore_parent_groups) noexcept {
    const float clamped_self = std::clamp(self_alpha, 0.0f, 1.0f);
    if (ignore_parent_groups) {
        return clamped_self;
    }
    const float clamped_parent = std::clamp(parent_alpha, 0.0f, 1.0f);
    return clamped_parent * clamped_self;
}

void submit_ui_quads(RenderBackend& backend, const std::vector<UiQuadItem>& items) {
    for (const auto& item : items) {
        const float effective_alpha = std::clamp(item.tint.a * item.group_alpha, 0.0f, 1.0f);
        if (effective_alpha <= 0.0f || item.screen_rect.width <= 0.0f ||
            item.screen_rect.height <= 0.0f) {
            continue;
        }
        backend.draw_quad(QuadDrawCmd{
            item.texture,
            item.screen_rect,
            item.uv,
            Color{item.tint.r, item.tint.g, item.tint.b, effective_alpha},
        });
    }
}

} // namespace unitas
