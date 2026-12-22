#include "test_harness.hpp"

#include "proscenia/render/metal_render_backend.hpp"

#include <vector>

void register_metal_tests() {
    proscenia::test::register_test("render.metal_offscreen_textured_quad", [] {
        proscenia::MetalRenderBackend metal;
        auto init_r = metal.initialize(16u, 16u);
        if (!init_r) {
            // Headless VM / CI without Metal device is acceptable; verify explicit error.
            PROSCENIA_EXPECT(init_r.error().code == proscenia::ErrorCode::Unsupported);
            return;
        }

        // Upload a 2x2 solid bright green texture.
        std::vector<uint8_t> tex(2u * 2u * 4u);
        for (size_t i = 0; i < 4u; ++i) {
            tex[i * 4 + 0] = 0;
            tex[i * 4 + 1] = 255;
            tex[i * 4 + 2] = 0;
            tex[i * 4 + 3] = 255;
        }
        auto th = metal.create_texture_rgba8(2u, 2u, tex);
        PROSCENIA_EXPECT(th.has_value());
        if (!th) return;

        // Clear to blue, draw green quad on left half [0..8, 0..16].
        proscenia::FrameClearParams clear{};
        clear.color = {0.0f, 0.0f, 1.0f, 1.0f};
        metal.begin_frame(clear);
        metal.draw_quad(proscenia::QuadDrawCmd{
            th.value(),
            proscenia::Rect{0.0f, 0.0f, 8.0f, 16.0f},
            proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f},
            proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f},
        });
        metal.end_frame();

        auto px_r = metal.readback_rgba8();
        PROSCENIA_EXPECT(px_r.has_value());
        if (px_r) {
            const auto& px = px_r.value();
            // Pixel (2, 8) should be green.
            const size_t left = (8u * 16u + 2u) * 4u;
            PROSCENIA_EXPECT(px[left + 0] < 10 && px[left + 1] > 245 && px[left + 2] < 10 &&
                          px[left + 3] > 245);
            // Pixel (12, 8) should be blue clear color.
            const size_t right = (8u * 16u + 12u) * 4u;
            PROSCENIA_EXPECT(px[right + 0] < 10 && px[right + 1] < 10 && px[right + 2] > 245 &&
                          px[right + 3] > 245);
        }

        metal.destroy_texture(th.value());
        metal.shutdown();
    });

    proscenia::test::register_test("render.metal_top_down_orientation", [] {
        proscenia::MetalRenderBackend metal;
        auto init_r = metal.initialize(16u, 16u);
        if (!init_r) {
            PROSCENIA_EXPECT(init_r.error().code == proscenia::ErrorCode::Unsupported);
            return;
        }
        // Top-down 2x2 texture: row 0 (top) = red, row 1 (bottom) = green.
        const std::vector<uint8_t> tex{
            255, 0, 0, 255,   255, 0, 0, 255,
            0, 255, 0, 255,   0, 255, 0, 255,
        };
        auto th = metal.create_texture_rgba8(2u, 2u, tex);
        PROSCENIA_EXPECT(th.has_value());
        if (!th) return;

        metal.begin_frame(proscenia::FrameClearParams{{0.0f, 0.0f, 0.0f, 1.0f}, true, true});
        metal.draw_quad(proscenia::QuadDrawCmd{
            th.value(),
            proscenia::Rect{0.0f, 0.0f, 16.0f, 16.0f},
            proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f},
            proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f},
        });
        metal.end_frame();

        auto px_r = metal.readback_rgba8();
        PROSCENIA_EXPECT(px_r.has_value());
        if (px_r) {
            const auto& px = px_r.value();
            const size_t top = (1u * 16u + 8u) * 4u;
            const size_t bot = (14u * 16u + 8u) * 4u;
            PROSCENIA_EXPECT(px[top + 0] > 245 && px[top + 1] < 10 && px[top + 2] < 10);
            PROSCENIA_EXPECT(px[bot + 0] < 10 && px[bot + 1] > 245 && px[bot + 2] < 10);
        }
        metal.destroy_texture(th.value());
        metal.shutdown();
    });
}
