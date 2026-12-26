#include "proscenia/engine/ui_layout.hpp"

#include <algorithm>
#include <cmath>

namespace proscenia {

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
    static constexpr std::array<uint32_t, 6> kQuadIndices{0u, 1u, 2u, 0u, 2u, 3u};
    for (const auto& item : items) {
        const float effective_alpha = std::clamp(item.tint.a * item.group_alpha, 0.0f, 1.0f);
        if (effective_alpha <= 0.0f || item.screen_rect.width <= 0.0f ||
            item.screen_rect.height <= 0.0f) {
            continue;
        }
        const Color col{item.tint.r, item.tint.g, item.tint.b, effective_alpha};
        if (item.mask_texture != kNullTextureHandle) {
            const float x0 = item.screen_rect.x;
            const float y0 = item.screen_rect.y;
            const float x1 = x0 + item.screen_rect.width;
            const float y1 = y0 + item.screen_rect.height;
            const float u0 = item.uv.x;
            const float v0 = item.uv.y;
            const float u1 = u0 + item.uv.width;
            const float v1 = v0 + item.uv.height;
            std::array<Vertex2D, 4> qv{{
                Vertex2D{x0, y0, u0, v0, col},
                Vertex2D{x1, y0, u1, v0, col},
                Vertex2D{x1, y1, u1, v1, col},
                Vertex2D{x0, y1, u0, v1, col},
            }};
            if (std::fabs(item.rotation_rad) > 1e-4f) {
                const float cx = (x0 + x1) * 0.5f;
                const float cy = (y0 + y1) * 0.5f;
                const float cs = std::cos(item.rotation_rad);
                const float sn = std::sin(item.rotation_rad);
                for (auto& v : qv) {
                    const float dx = v.x - cx;
                    const float dy = v.y - cy;
                    v.x = cx + dx * cs - dy * sn;
                    v.y = cy + dx * sn + dy * cs;
                }
            }
            Draw2DOptions opts{};
            opts.mask_texture = item.mask_texture;
            backend.draw_indexed_triangles_ex(item.texture, qv, kQuadIndices, opts);
            continue;
        }
        backend.draw_quad(QuadDrawCmd{
            item.texture,
            item.screen_rect,
            item.uv,
            col,
            item.rotation_rad,
        });
    }
}

std::vector<Rect> solve_layout_group_children(const Rect& container_rect,
                                              const LayoutGroupSpec& spec,
                                              const std::vector<Vec2>& child_sizes,
                                              const std::vector<Vec2>& child_flex) {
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
    std::vector<float> main_sizes(n), cross_sizes(n), flex_main(n, 0.0f);
    const float inner_main = horiz ? inner_w : inner_h;
    const float inner_cross = horiz ? inner_h : inner_w;
    const bool expand_main = horiz ? spec.force_expand_width : spec.force_expand_height;
    const bool expand_cross = horiz ? spec.force_expand_height : spec.force_expand_width;
    const bool ctrl_main = horiz ? spec.control_width : spec.control_height;
    const bool ctrl_cross = horiz ? spec.control_height : spec.control_width;
    const float total_spacing = spec.spacing * static_cast<float>(n > 1u ? n - 1u : 0u);

    float sum_main = 0.0f;
    float sum_flex = 0.0f;
    for (size_t i = 0; i < n; ++i) {
        main_sizes[i] = std::max(0.0f, horiz ? child_sizes[i].x : child_sizes[i].y);
        cross_sizes[i] = std::max(0.0f, horiz ? child_sizes[i].y : child_sizes[i].x);
        if (i < child_flex.size()) {
            const float f = horiz ? child_flex[i].x : child_flex[i].y;
            if (f > 0.0f) flex_main[i] = f;
        }
        if (ctrl_cross) {
            if (expand_cross) {
                cross_sizes[i] = inner_cross;
            } else if (inner_cross > 0.0f && cross_sizes[i] > inner_cross) {
                cross_sizes[i] = inner_cross;
            }
        }
        sum_main += main_sizes[i];
        sum_flex += flex_main[i];
    }

    const float avail_main = std::max(0.0f, inner_main - total_spacing);
    if (ctrl_main && avail_main > 0.0f) {
        if (avail_main > sum_main) {
            const float extra = avail_main - sum_main;
            if (sum_flex > 0.0f) {
                for (size_t i = 0; i < n; ++i) {
                    main_sizes[i] += extra * (flex_main[i] / sum_flex);
                }
                sum_main = avail_main;
            } else if (expand_main) {
                const float per = extra / static_cast<float>(n);
                for (float& ms : main_sizes) ms += per;
                sum_main = avail_main;
            }
        } else if (sum_main > avail_main && sum_main > 1e-4f) {
            const float ratio = avail_main / sum_main;
            for (float& ms : main_sizes) ms *= ratio;
            sum_main = avail_main;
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

void append_nine_slice_quads(std::vector<UiQuadItem>& out, TextureHandle texture,
                             const Rect& dest_rect, const Rect& sprite_rect,
                             const Vec4& sprite_border, uint32_t texture_width,
                             uint32_t texture_height, float scale_factor,
                             const Color& tint, float group_alpha, float rotation_rad,
                             bool flip_x, bool flip_y) {
    if (texture == kNullTextureHandle || dest_rect.width <= 0.0f || dest_rect.height <= 0.0f) {
        return;
    }
    const Rect base_uv = sprite_rect_to_top_down_uv(sprite_rect, texture_width, texture_height);
    // Unity Sprite.border: x=left, y=bottom, z=right, w=top (sprite pixels).
    const float bl_src = std::max(0.0f, sprite_border.x);
    const float bb_src = std::max(0.0f, sprite_border.y);
    const float br_src = std::max(0.0f, sprite_border.z);
    const float bt_src = std::max(0.0f, sprite_border.w);
    if ((bl_src + br_src <= 0.01f && bt_src + bb_src <= 0.01f) ||
        sprite_rect.width <= 0.0f || sprite_rect.height <= 0.0f) {
        Rect uv = base_uv;
        if (flip_x) {
            uv.x += uv.width;
            uv.width = -uv.width;
        }
        if (flip_y) {
            uv.y += uv.height;
            uv.height = -uv.height;
        }
        out.push_back(UiQuadItem{texture, dest_rect, uv, tint, group_alpha, rotation_rad});
        return;
    }

    const float sc = scale_factor > 0.01f ? scale_factor : 1.0f;
    float dl = bl_src * sc;
    float dr = br_src * sc;
    float dt = bt_src * sc;
    float db = bb_src * sc;
    if (dl + dr > dest_rect.width && (dl + dr) > 0.0f) {
        const float k = dest_rect.width / (dl + dr);
        dl *= k;
        dr *= k;
    }
    if (dt + db > dest_rect.height && (dt + db) > 0.0f) {
        const float k = dest_rect.height / (dt + db);
        dt *= k;
        db *= k;
    }

    const float xs[4]{dest_rect.x, dest_rect.x + dl, dest_rect.x + dest_rect.width - dr,
                      dest_rect.x + dest_rect.width};
    const float ys[4]{dest_rect.y, dest_rect.y + dt, dest_rect.y + dest_rect.height - db,
                      dest_rect.y + dest_rect.height};
    const float u_l = (bl_src / sprite_rect.width) * base_uv.width;
    const float u_r = (br_src / sprite_rect.width) * base_uv.width;
    const float v_t = (bt_src / sprite_rect.height) * base_uv.height;
    const float v_b = (bb_src / sprite_rect.height) * base_uv.height;
    const float us[4]{base_uv.x, base_uv.x + u_l, base_uv.x + base_uv.width - u_r,
                      base_uv.x + base_uv.width};
    const float vs[4]{base_uv.y, base_uv.y + v_t, base_uv.y + base_uv.height - v_b,
                      base_uv.y + base_uv.height};

    const bool rotated = std::fabs(rotation_rad) > 1e-4f;
    const float dest_cx = dest_rect.x + dest_rect.width * 0.5f;
    const float dest_cy = dest_rect.y + dest_rect.height * 0.5f;
    const float cs = rotated ? std::cos(rotation_rad) : 1.0f;
    const float sn = rotated ? std::sin(rotation_rad) : 0.0f;

    for (int row = 0; row < 3; ++row) {
        const float h = ys[row + 1] - ys[row];
        if (h <= 0.01f) continue;
        for (int col = 0; col < 3; ++col) {
            const float w = xs[col + 1] - xs[col];
            if (w <= 0.01f) continue;
            float rx = flip_x ? (dest_rect.x + dest_rect.width - (xs[col] - dest_rect.x + w))
                              : xs[col];
            float ry = flip_y ? (dest_rect.y + dest_rect.height - (ys[row] - dest_rect.y + h))
                              : ys[row];
            Rect quv{us[col], vs[row], us[col + 1] - us[col], vs[row + 1] - vs[row]};
            if (flip_x) {
                quv.x += quv.width;
                quv.width = -quv.width;
            }
            if (flip_y) {
                quv.y += quv.height;
                quv.height = -quv.height;
            }
            if (rotated) {
                const float dx = (rx + w * 0.5f) - dest_cx;
                const float dy = (ry + h * 0.5f) - dest_cy;
                const float rcx = dest_cx + dx * cs - dy * sn;
                const float rcy = dest_cy + dx * sn + dy * cs;
                rx = rcx - w * 0.5f;
                ry = rcy - h * 0.5f;
            }
            out.push_back(UiQuadItem{
                texture,
                Rect{rx, ry, w, h},
                quv,
                tint,
                group_alpha,
                rotated ? rotation_rad : 0.0f,
            });
        }
    }
}

} // namespace proscenia
