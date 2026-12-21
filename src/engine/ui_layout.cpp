#include "unitas/engine/ui_layout.hpp"

#include <algorithm>
#include <cmath>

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
            item.rotation_rad,
        });
    }
}

std::vector<Rect> solve_layout_group_children(const Rect& container_rect,
                                              const LayoutGroupSpec& spec,
                                              const std::vector<Vec2>& child_sizes) {
    std::vector<Rect> out(child_sizes.size());
    if (child_sizes.empty() || spec.kind == LayoutGroupKind::None) return out;

    const float inner_x = container_rect.x + spec.padding_left;
    const float inner_y = container_rect.y + spec.padding_top;
    const float inner_w =
        std::max(0.0f, container_rect.width - spec.padding_left - spec.padding_right);
    const float inner_h =
        std::max(0.0f, container_rect.height - spec.padding_top - spec.padding_bottom);
    const int align_col = std::clamp(spec.child_alignment % 3, 0, 2); // 0=L, 1=C, 2=R
    const int align_row = std::clamp(spec.child_alignment / 3, 0, 2); // 0=T, 1=M, 2=B
    const float ax = static_cast<float>(align_col) * 0.5f;
    const float ay = static_cast<float>(align_row) * 0.5f;
    const size_t n = child_sizes.size();

    if (spec.kind == LayoutGroupKind::Grid) {
        const float cw = std::max(1.0f, spec.cell_size.x);
        const float ch = std::max(1.0f, spec.cell_size.y);
        const float sx = spec.grid_spacing.x;
        const float sy = spec.grid_spacing.y;
        size_t cols = 1;
        if (spec.constraint == 1 && spec.constraint_count > 0) {
            cols = static_cast<size_t>(spec.constraint_count);
        } else if (spec.constraint == 2 && spec.constraint_count > 0) {
            const size_t rows = static_cast<size_t>(spec.constraint_count);
            cols = (n + rows - 1u) / rows;
        } else {
            cols = static_cast<size_t>(
                std::max(1.0f, std::floor((inner_w + sx) / (cw + sx))));
        }
        const size_t rows = (n + cols - 1u) / cols;
        const float total_w =
            static_cast<float>(cols) * cw + static_cast<float>(cols > 0 ? cols - 1u : 0u) * sx;
        const float total_h =
            static_cast<float>(rows) * ch + static_cast<float>(rows > 0 ? rows - 1u : 0u) * sy;
        const float start_x = inner_x + (inner_w - total_w) * ax;
        const float start_y = inner_y + (inner_h - total_h) * ay;
        for (size_t i = 0; i < n; ++i) {
            const size_t r = i / cols;
            const size_t c = i % cols;
            out[i] = Rect{
                start_x + static_cast<float>(c) * (cw + sx),
                start_y + static_cast<float>(r) * (ch + sy),
                cw,
                ch,
            };
        }
        return out;
    }

    const bool horiz = (spec.kind == LayoutGroupKind::Horizontal);
    std::vector<float> main_sizes(n), cross_sizes(n);
    const float inner_main = horiz ? inner_w : inner_h;
    const float inner_cross = horiz ? inner_h : inner_w;
    const bool expand_main = horiz ? spec.force_expand_width : spec.force_expand_height;
    const bool expand_cross = horiz ? spec.force_expand_height : spec.force_expand_width;
    const bool ctrl_main = horiz ? spec.control_width : spec.control_height;
    const bool ctrl_cross = horiz ? spec.control_height : spec.control_width;
    const float total_spacing = spec.spacing * static_cast<float>(n > 1u ? n - 1u : 0u);

    float sum_main = 0.0f;
    for (size_t i = 0; i < n; ++i) {
        main_sizes[i] = std::max(0.0f, horiz ? child_sizes[i].x : child_sizes[i].y);
        cross_sizes[i] = std::max(0.0f, horiz ? child_sizes[i].y : child_sizes[i].x);
        if (ctrl_cross && expand_cross) {
            cross_sizes[i] = inner_cross;
        }
        sum_main += main_sizes[i];
    }
    if (expand_main && inner_main > sum_main + total_spacing) {
        const float extra = (inner_main - sum_main - total_spacing) / static_cast<float>(n);
        if (ctrl_main) {
            for (float& ms : main_sizes) ms += extra;
            sum_main = inner_main - total_spacing;
        }
    }
    const float total_main = sum_main + total_spacing;
    const float align_main = horiz ? ax : ay;
    const float align_cross = horiz ? ay : ax;
    float cursor = (horiz ? inner_x : inner_y) + (inner_main - total_main) * align_main;
    const float cross_base = horiz ? inner_y : inner_x;

    for (size_t step = 0; step < n; ++step) {
        const size_t i = spec.reverse_arrangement ? (n - 1u - step) : step;
        const float cpos = cross_base + (inner_cross - cross_sizes[i]) * align_cross;
        if (horiz) {
            out[i] = Rect{cursor, cpos, main_sizes[i], cross_sizes[i]};
        } else {
            out[i] = Rect{cpos, cursor, cross_sizes[i], main_sizes[i]};
        }
        cursor += main_sizes[i] + spec.spacing;
    }
    return out;
}

} // namespace unitas
