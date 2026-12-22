#include "proscenia/core/math.hpp"

namespace proscenia {

Mat4 Mat4::trs(const Vec3& translation, const Quat& rotation, const Vec3& scale) noexcept {
    const float xx = rotation.x * rotation.x;
    const float yy = rotation.y * rotation.y;
    const float zz = rotation.z * rotation.z;
    const float xy = rotation.x * rotation.y;
    const float xz = rotation.x * rotation.z;
    const float yz = rotation.y * rotation.z;
    const float wx = rotation.w * rotation.x;
    const float wy = rotation.w * rotation.y;
    const float wz = rotation.w * rotation.z;

    Mat4 out = Mat4::identity();
    out.m[0] = (1.0f - 2.0f * (yy + zz)) * scale.x;
    out.m[1] = (2.0f * (xy + wz)) * scale.x;
    out.m[2] = (2.0f * (xz - wy)) * scale.x;
    out.m[3] = 0.0f;

    out.m[4] = (2.0f * (xy - wz)) * scale.y;
    out.m[5] = (1.0f - 2.0f * (xx + zz)) * scale.y;
    out.m[6] = (2.0f * (yz + wx)) * scale.y;
    out.m[7] = 0.0f;

    out.m[8] = (2.0f * (xz + wy)) * scale.z;
    out.m[9] = (2.0f * (yz - wx)) * scale.z;
    out.m[10] = (1.0f - 2.0f * (xx + yy)) * scale.z;
    out.m[11] = 0.0f;

    out.m[12] = translation.x;
    out.m[13] = translation.y;
    out.m[14] = translation.z;
    out.m[15] = 1.0f;
    return out;
}

Vec3 Mat4::transform_point(const Vec3& p) const noexcept {
    return {
        m[0] * p.x + m[4] * p.y + m[8] * p.z + m[12],
        m[1] * p.x + m[5] * p.y + m[9] * p.z + m[13],
        m[2] * p.x + m[6] * p.y + m[10] * p.z + m[14],
    };
}

Mat4 operator*(const Mat4& a, const Mat4& b) noexcept {
    Mat4 out{};
    for (size_t col = 0; col < 4; ++col) {
        for (size_t row = 0; row < 4; ++row) {
            float sum = 0.0f;
            for (size_t k = 0; k < 4; ++k) {
                sum += a.m[k * 4 + row] * b.m[col * 4 + k];
            }
            out.m[col * 4 + row] = sum;
        }
    }
    return out;
}

} // namespace proscenia
