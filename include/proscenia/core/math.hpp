#pragma once

#include <array>
#include <cstdint>

namespace proscenia {

struct Vec2 {
    float x = 0.0f;
    float y = 0.0f;
};

struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;

    static constexpr Vec3 zero() noexcept { return {0.0f, 0.0f, 0.0f}; }
    static constexpr Vec3 one() noexcept { return {1.0f, 1.0f, 1.0f}; }
};

struct Vec4 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float w = 0.0f;
};

struct Quat {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float w = 1.0f;

    static constexpr Quat identity() noexcept { return {0.0f, 0.0f, 0.0f, 1.0f}; }
};

struct Color {
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
    float a = 1.0f;
};

struct Rect {
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
};

// Column-major 4x4 matrix matching standard GPU/Metal uniform layout.
struct Mat4 {
    std::array<float, 16> m{};

    static constexpr Mat4 identity() noexcept {
        Mat4 out{};
        out.m[0] = 1.0f;
        out.m[5] = 1.0f;
        out.m[10] = 1.0f;
        out.m[15] = 1.0f;
        return out;
    }

    static Mat4 trs(const Vec3& translation, const Quat& rotation, const Vec3& scale) noexcept;
    [[nodiscard]] Vec3 transform_point(const Vec3& p) const noexcept;
};

Mat4 operator*(const Mat4& a, const Mat4& b) noexcept;

} // namespace proscenia
