#include "proscenia/engine/unity_object_bridge.hpp"

#include "bridge_internal.hpp"

#include "proscenia/assets/object_decoders.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace proscenia {

using namespace bridge_detail;

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kRadToDeg = 180.0f / kPi;

// Clean-room per-object extra state for extended 2D physics, SpriteAtlas, and Gizmos.
struct Rigidbody2DExtra {
    int32_t collision_detection_mode = 0; // Discrete
    int32_t interpolation = 0;            // None
    int32_t sleep_mode = 1;               // StartAwake
    Vec2 center_of_mass{0.0f, 0.0f};
    float inertia = 1.0f;
    bool use_auto_mass = false;
    const NativeAssetObject* shared_material = nullptr;
};

struct Collider2DExtra {
    const NativeAssetObject* shared_material = nullptr;
    float density = 1.0f;
    int32_t capsule_direction = 0; // Vertical
    std::vector<std::vector<Vec2>> paths;
    float edge_radius = 0.0f;
    int32_t composite_geometry_type = 0; // Outlines
};

struct PhysicsMaterial2DExtra {
    float bounciness = 0.0f;
    float friction = 0.4f; // Unity default PhysicsMaterial2D friction
};

struct SpriteAtlasExtra {
    bool decoded = false;
    bool is_variant = false;
    std::string tag_utf8;
    std::u16string tag_utf16;
    std::vector<std::string> packed_sprite_names;
    std::vector<PPtr> packed_sprites;
};

struct Bridge2DCoreState {
    Color gizmos_color{1.0f, 1.0f, 1.0f, 1.0f};
    Mat4 gizmos_matrix = Mat4::identity();
    std::unordered_map<const NativeAssetObject*, Rigidbody2DExtra> rb2d;
    std::unordered_map<const NativeAssetObject*, Collider2DExtra> col2d;
    std::unordered_map<const NativeAssetObject*, PhysicsMaterial2DExtra> mat2d;
    std::unordered_map<const NativeAssetObject*, SpriteAtlasExtra> sprite_atlases;
};

std::unordered_map<const UnityObjectBridge*, Bridge2DCoreState>& core_2d_states() {
    static std::unordered_map<const UnityObjectBridge*, Bridge2DCoreState> s_states;
    return s_states;
}

Bridge2DCoreState& get_state(const UnityObjectBridge* bridge) {
    return core_2d_states()[bridge];
}

// ---------- Value / String / Math helpers ----------

std::string read_str_any(proscenia_script_host_t* h, const proscenia_value_t& v,
                         size_t max_chars = 1024u) {
    if (v.kind == PROSCENIA_VAL_UTF8_VIEW || v.kind == PROSCENIA_VAL_PTR) {
        return uwr_read_span_or_str(v);
    }
    if (v.kind == PROSCENIA_VAL_OBJECT && v.as.obj != PROSCENIA_VM_HANDLE_NULL) {
        return read_managed_string_utf8(h, v.as.obj, max_chars);
    }
    return {};
}

proscenia_script_status_t return_str_or_view(proscenia_script_host_t* h,
                                             const std::string& stable_utf8,
                                             proscenia_value_t* out_res,
                                             proscenia_error_buf_t* out_err) {
    if (!out_res) return PROSCENIA_SCRIPT_OK;
    if (h && h->vtable && h->vtable->create_string) {
        proscenia_vm_object_t sobj = PROSCENIA_VM_HANDLE_NULL;
        const proscenia_utf8_view_t view{stable_utf8.data(), stable_utf8.size()};
        if (h->vtable->create_string(h, view, &sobj, out_err) == PROSCENIA_SCRIPT_OK &&
            sobj != PROSCENIA_VM_HANDLE_NULL) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = sobj;
            return PROSCENIA_SCRIPT_OK;
        }
    }
    out_res->kind = PROSCENIA_VAL_UTF8_VIEW;
    out_res->as.utf8 = proscenia_utf8_view_t{stable_utf8.data(), stable_utf8.size()};
    return PROSCENIA_SCRIPT_OK;
}

void write_span_u16(uint32_t argc, const proscenia_value_t* argv, uint32_t idx,
                    const std::u16string& s) {
    if (idx < argc && argv[idx].kind == PROSCENIA_VAL_PTR && argv[idx].as.ptr) {
        auto* span = static_cast<ManagedSpanWrapper*>(argv[idx].as.ptr);
        span->begin = s.c_str();
        span->length = static_cast<int32_t>(s.size());
    }
}

float read_f32(const proscenia_value_t& v, float fallback = 0.0f) noexcept {
    if (v.kind == PROSCENIA_VAL_F32) return v.as.f32;
    if (v.kind == PROSCENIA_VAL_F64) return static_cast<float>(v.as.f64);
    if (v.kind == PROSCENIA_VAL_I32) return static_cast<float>(v.as.i32);
    if (v.kind == PROSCENIA_VAL_U32) return static_cast<float>(v.as.u32);
    return fallback;
}

int32_t read_i32(const proscenia_value_t& v, int32_t fallback = 0) noexcept {
    if (v.kind == PROSCENIA_VAL_I32 || v.kind == PROSCENIA_VAL_BOOL) return v.as.i32;
    if (v.kind == PROSCENIA_VAL_U32) return static_cast<int32_t>(v.as.u32);
    if (v.kind == PROSCENIA_VAL_I64) return static_cast<int32_t>(v.as.i64);
    if (v.kind == PROSCENIA_VAL_U64) return static_cast<int32_t>(v.as.u64);
    return fallback;
}

Vec2 read_vec2(const proscenia_value_t& v, Vec2 fallback = Vec2{0.0f, 0.0f}) noexcept {
    if (v.kind == PROSCENIA_VAL_VEC2) return Vec2{v.as.v2.x, v.as.v2.y};
    if (v.kind == PROSCENIA_VAL_VEC3) return Vec2{v.as.v3.x, v.as.v3.y};
    if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) {
        Vec2 out{};
        std::memcpy(&out, v.as.ptr, sizeof(Vec2));
        return out;
    }
    return fallback;
}

void write_vec2(uint32_t argc, const proscenia_value_t* argv, uint32_t ptr_idx,
                proscenia_value_t* out_res, Vec2 v) noexcept {
    if (ptr_idx < argc && argv[ptr_idx].kind == PROSCENIA_VAL_PTR && argv[ptr_idx].as.ptr) {
        std::memcpy(argv[ptr_idx].as.ptr, &v, sizeof(Vec2));
    } else if (out_res) {
        out_res->kind = PROSCENIA_VAL_VEC2;
        out_res->as.v2 = {v.x, v.y};
    }
}

Quat quat_from_z_deg(float deg) noexcept {
    const float half = deg * (kDegToRad * 0.5f);
    return Quat{0.0f, 0.0f, std::sin(half), std::cos(half)};
}

float z_deg_from_quat(const Quat& q) noexcept {
    const float siny_cosp = 2.0f * (q.w * q.z + q.x * q.y);
    const float cosy_cosp = 1.0f - 2.0f * (q.y * q.y + q.z * q.z);
    return std::atan2(siny_cosp, cosy_cosp) * kRadToDeg;
}

Vec2 rotate_vec2_z(Vec2 v, float deg) noexcept {
    const float rad = deg * kDegToRad;
    const float c = std::cos(rad);
    const float s = std::sin(rad);
    return Vec2{v.x * c - v.y * s, v.x * s + v.y * c};
}

// IEEE 754 binary32 <-> binary16 conversion (portable, zero UB).
uint16_t float_to_half(float f) noexcept {
    uint32_t bits = 0u;
    std::memcpy(&bits, &f, sizeof(bits));
    const uint32_t sign = (bits >> 16u) & 0x8000u;
    const uint32_t raw_exp = (bits >> 23u) & 0xFFu;
    uint32_t mant = bits & 0x007FFFFFu;

    if (raw_exp == 0xFFu) {
        return static_cast<uint16_t>(sign | 0x7C00u | (mant != 0u ? 0x0200u : 0u));
    }

    int32_t exp = static_cast<int32_t>(raw_exp) - 127 + 15;
    if (exp <= 0) {
        if (exp < -10) return static_cast<uint16_t>(sign);
        mant |= 0x00800000u;
        const uint32_t shift = static_cast<uint32_t>(14 - exp);
        const uint32_t round = 1u << (shift - 1u);
        return static_cast<uint16_t>(sign | ((mant + round) >> shift));
    }
    if (exp >= 31) {
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    // Round to nearest (ties away from zero / simple half-ulp rounding).
    mant += 0x00001000u;
    if ((mant & 0x00800000u) != 0u) {
        mant = 0u;
        ++exp;
        if (exp >= 31) {
            return static_cast<uint16_t>(sign | 0x7C00u);
        }
    }
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10u) | (mant >> 13u));
}

float half_to_float(uint16_t h) noexcept {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16u;
    uint32_t exp = static_cast<uint32_t>((h >> 10u) & 0x1Fu);
    uint32_t mant = static_cast<uint32_t>(h & 0x03FFu);
    uint32_t bits = 0u;

    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            int32_t e = -14;
            while ((mant & 0x0400u) == 0u) {
                mant <<= 1u;
                --e;
            }
            mant &= 0x03FFu;
            bits = sign | (static_cast<uint32_t>(e + 127) << 23u) | (mant << 13u);
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13u);
    } else {
        bits = sign | ((exp + 112u) << 23u) | (mant << 13u);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

// IEC 61966-2-1 sRGB <-> Linear transfer functions.
float gamma_to_linear(float v) noexcept {
    if (std::isnan(v)) return v;
    const float s = (v < 0.0f) ? -1.0f : 1.0f;
    const float a = std::fabs(v);
    const float res =
        (a <= 0.04045f) ? (a / 12.92f) : std::pow((a + 0.055f) / 1.055f, 2.4f);
    return s * res;
}

float linear_to_gamma(float v) noexcept {
    if (std::isnan(v)) return v;
    const float s = (v < 0.0f) ? -1.0f : 1.0f;
    const float a = std::fabs(v);
    const float res =
        (a <= 0.0031308f) ? (a * 12.92f) : (1.055f * std::pow(a, 1.0f / 2.4f) - 0.055f);
    return s * res;
}

// Deterministic classic 2D gradient Perlin noise mapped to [0, 1].
float perlin_fade(float t) noexcept {
    return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

float perlin_lerp(float a, float b, float t) noexcept {
    return a + t * (b - a);
}

float perlin_grad2(uint8_t hash, float x, float y) noexcept {
    switch (hash & 7u) {
    case 0u: return x + y;
    case 1u: return -x + y;
    case 2u: return x - y;
    case 3u: return -x - y;
    case 4u: return x;
    case 5u: return -x;
    case 6u: return y;
    default: return -y;
    }
}

float perlin_noise_2d(float x, float y) noexcept {
    static const uint8_t kPerm[256] = {
        151, 160, 137, 91,  90,  15,  131, 13,  201, 95,  96,  53,  194, 233, 7,   225,
        140, 36,  103, 30,  69,  142, 8,   99,  37,  240, 21,  10,  23,  190, 6,   148,
        247, 120, 234, 75,  0,   26,  197, 62,  94,  252, 219, 203, 117, 35,  11,  32,
        57,  177, 33,  88,  237, 149, 56,  87,  174, 20,  125, 136, 171, 168, 68,  175,
        74,  165, 71,  134, 139, 48,  27,  166, 77,  146, 158, 231, 83,  111, 229, 122,
        60,  211, 133, 230, 220, 105, 92,  41,  55,  46,  245, 40,  244, 102, 143, 54,
        65,  25,  63,  161, 1,   216, 80,  73,  209, 76,  132, 187, 208, 89,  18,  169,
        200, 196, 135, 130, 116, 188, 159, 86,  164, 100, 109, 198, 173, 186, 3,   64,
        52,  217, 226, 250, 124, 123, 5,   202, 38,  147, 118, 126, 255, 82,  85,  212,
        207, 206, 59,  227, 47,  16,  58,  17,  182, 189, 28,  42,  223, 183, 170, 213,
        119, 248, 152, 2,   44,  154, 163, 70,  221, 153, 101, 155, 167, 43,  172, 9,
        129, 22,  39,  253, 19,  98,  108, 110, 79,  113, 224, 232, 178, 185, 112, 104,
        218, 246, 97,  228, 251, 34,  242, 193, 238, 210, 144, 12,  191, 179, 162, 241,
        81,  51,  145, 235, 249, 14,  239, 107, 49,  192, 214, 31,  181, 199, 106, 157,
        184, 84,  204, 176, 115, 121, 50,  45,  127, 4,   150, 254, 138, 236, 205, 93,
        222, 114, 67,  29,  24,  72,  243, 141, 128, 195, 78,  66,  215, 61,  156, 180};

    const double fx = std::floor(static_cast<double>(x));
    const double fy = std::floor(static_cast<double>(y));
    const uint32_t xi = static_cast<uint32_t>(static_cast<int64_t>(fx) & 255);
    const uint32_t yi = static_cast<uint32_t>(static_cast<int64_t>(fy) & 255);
    const float xf = static_cast<float>(static_cast<double>(x) - fx);
    const float yf = static_cast<float>(static_cast<double>(y) - fy);

    const float u = perlin_fade(xf);
    const float v = perlin_fade(yf);

    const uint8_t aa = kPerm[(static_cast<uint32_t>(kPerm[xi]) + yi) & 255u];
    const uint8_t ab = kPerm[(static_cast<uint32_t>(kPerm[xi]) + ((yi + 1u) & 255u)) & 255u];
    const uint8_t ba = kPerm[(static_cast<uint32_t>(kPerm[(xi + 1u) & 255u]) + yi) & 255u];
    const uint8_t bb =
        kPerm[(static_cast<uint32_t>(kPerm[(xi + 1u) & 255u]) + ((yi + 1u) & 255u)) & 255u];

    const float x1 = perlin_lerp(perlin_grad2(aa, xf, yf), perlin_grad2(ba, xf - 1.0f, yf), u);
    const float x2 =
        perlin_lerp(perlin_grad2(ab, xf, yf - 1.0f), perlin_grad2(bb, xf - 1.0f, yf - 1.0f), u);
    // Theoretical range for these gradients is approximately [-1, 1]; map to [0, 1].
    const float raw = perlin_lerp(x1, x2, v);
    return std::clamp(raw * 0.5f + 0.5f, 0.0f, 1.0f);
}

// ---------- 2D Collider Geometry helpers ----------

void collider_world_pos_scale(const NativeAssetObject* col, Vec2& out_origin,
                              Vec2& out_scale) noexcept {
    Vec3 pos = Vec3::zero();
    Vec3 scale{1.0f, 1.0f, 1.0f};
    if (col && col->owner_go && col->owner_go->transform) {
        const auto* cur = col->owner_go->transform;
        int guard = 0;
        while (cur && guard++ < 64) {
            pos.x = pos.x * cur->local_scale.x + cur->local_position.x;
            pos.y = pos.y * cur->local_scale.y + cur->local_position.y;
            pos.z = pos.z * cur->local_scale.z + cur->local_position.z;
            scale.x *= cur->local_scale.x;
            scale.y *= cur->local_scale.y;
            scale.z *= cur->local_scale.z;
            cur = cur->parent;
        }
    }
    out_origin = Vec2{pos.x, pos.y};
    out_scale = Vec2{std::fabs(scale.x), std::fabs(scale.y)};
}

Vec2 collider_world_center(const NativeAssetObject* col) noexcept {
    Vec2 origin{0.0f, 0.0f};
    Vec2 scale{1.0f, 1.0f};
    collider_world_pos_scale(col, origin, scale);
    const Vec2 off = col ? col->col2d_offset : Vec2{0.0f, 0.0f};
    return Vec2{origin.x + off.x * scale.x, origin.y + off.y * scale.y};
}

Vec2 collider_world_scale(const NativeAssetObject* col) noexcept {
    Vec2 origin{0.0f, 0.0f};
    Vec2 scale{1.0f, 1.0f};
    collider_world_pos_scale(col, origin, scale);
    return scale;
}

float point_to_segment_dist_sq(Vec2 p, Vec2 a, Vec2 b, Vec2& out_cp) noexcept {
    const float vx = b.x - a.x;
    const float vy = b.y - a.y;
    const float wx = p.x - a.x;
    const float wy = p.y - a.y;
    const float len2 = vx * vx + vy * vy;
    float t = 0.0f;
    if (len2 > 1e-12f) {
        t = std::clamp((wx * vx + wy * vy) / len2, 0.0f, 1.0f);
    }
    out_cp = Vec2{a.x + vx * t, a.y + vy * t};
    const float dx = p.x - out_cp.x;
    const float dy = p.y - out_cp.y;
    return dx * dx + dy * dy;
}

bool collider_overlap_point(const NativeAssetObject* col,
                            const std::vector<std::vector<Vec2>>* paths, Vec2 pt) noexcept {
    if (!col) return false;
    Vec2 origin{0.0f, 0.0f};
    Vec2 scale{1.0f, 1.0f};
    collider_world_pos_scale(col, origin, scale);
    if ((col->class_id == 60 || col->class_id == 66) && paths && !paths->empty()) {
        if (scale.x <= 1e-6f || scale.y <= 1e-6f) return false;
        const Vec2 lp{(pt.x - origin.x) / scale.x - col->col2d_offset.x,
                      (pt.y - origin.y) / scale.y - col->col2d_offset.y};
        for (const auto& path : *paths) {
            const size_t n = path.size();
            if (n < 3u) continue;
            bool inside = false;
            for (size_t i = 0u, j = n - 1u; i < n; j = i++) {
                const Vec2 a = path[j];
                const Vec2 b = path[i];
                Vec2 cp{};
                if (point_to_segment_dist_sq(lp, a, b, cp) <= 1e-10f) {
                    return true;
                }
                const bool crosses = ((a.y > lp.y) != (b.y > lp.y));
                if (crosses) {
                    const float x_int = (b.x - a.x) * (lp.y - a.y) / (b.y - a.y) + a.x;
                    if (lp.x < x_int) inside = !inside;
                }
            }
            if (inside) return true;
        }
        return false;
    }
    const Vec2 center{origin.x + col->col2d_offset.x * scale.x,
                      origin.y + col->col2d_offset.y * scale.y};
    const float dx = pt.x - center.x;
    const float dy = pt.y - center.y;
    if (col->class_id == 58) { // CircleCollider2D
        const float r = col->col2d_radius * std::max(scale.x, scale.y);
        return (dx * dx + dy * dy) <= (r * r);
    }
    const float hx = col->col2d_size.x * 0.5f * scale.x;
    const float hy = col->col2d_size.y * 0.5f * scale.y;
    return std::fabs(dx) <= hx && std::fabs(dy) <= hy;
}

Vec2 collider_closest_point(const NativeAssetObject* col,
                            const std::vector<std::vector<Vec2>>* paths, Vec2 pt) noexcept {
    if (!col) return pt;
    Vec2 origin{0.0f, 0.0f};
    Vec2 scale{1.0f, 1.0f};
    collider_world_pos_scale(col, origin, scale);
    if ((col->class_id == 60 || col->class_id == 66) && paths && !paths->empty()) {
        if (collider_overlap_point(col, paths, pt)) return pt;
        if (scale.x <= 1e-6f || scale.y <= 1e-6f) return pt;
        const Vec2 lp{(pt.x - origin.x) / scale.x - col->col2d_offset.x,
                      (pt.y - origin.y) / scale.y - col->col2d_offset.y};
        bool found = false;
        float best_d2 = 0.0f;
        Vec2 best_lp = lp;
        for (const auto& path : *paths) {
            const size_t n = path.size();
            if (n < 2u) continue;
            for (size_t i = 0u; i < n; ++i) {
                const Vec2 a = path[i];
                const Vec2 b = path[(i + 1u) % n];
                Vec2 cp{};
                const float d2 = point_to_segment_dist_sq(lp, a, b, cp);
                if (!found || d2 < best_d2) {
                    found = true;
                    best_d2 = d2;
                    best_lp = cp;
                }
            }
        }
        if (found) {
            return Vec2{origin.x + (best_lp.x + col->col2d_offset.x) * scale.x,
                        origin.y + (best_lp.y + col->col2d_offset.y) * scale.y};
        }
        return pt;
    }
    const Vec2 center{origin.x + col->col2d_offset.x * scale.x,
                      origin.y + col->col2d_offset.y * scale.y};
    const float dx = pt.x - center.x;
    const float dy = pt.y - center.y;
    if (col->class_id == 58) { // CircleCollider2D
        const float r = col->col2d_radius * std::max(scale.x, scale.y);
        const float d2 = dx * dx + dy * dy;
        if (d2 <= r * r || d2 <= 1e-12f) return pt;
        const float inv_d = r / std::sqrt(d2);
        return Vec2{center.x + dx * inv_d, center.y + dy * inv_d};
    }
    const float hx = col->col2d_size.x * 0.5f * scale.x;
    const float hy = col->col2d_size.y * 0.5f * scale.y;
    return Vec2{center.x + std::clamp(dx, -hx, hx), center.y + std::clamp(dy, -hy, hy)};
}

bool colliders_touching(const NativeAssetObject* a, const NativeAssetObject* b) noexcept {
    if (!a || !b || a == b) return false;
    const Vec2 ca = collider_world_center(a);
    const Vec2 cb = collider_world_center(b);
    const Vec2 sa = collider_world_scale(a);
    const Vec2 sb = collider_world_scale(b);
    const bool a_circle = (a->class_id == 58);
    const bool b_circle = (b->class_id == 58);

    if (a_circle && b_circle) {
        const float ra = a->col2d_radius * std::max(sa.x, sa.y);
        const float rb = b->col2d_radius * std::max(sb.x, sb.y);
        const float dx = ca.x - cb.x;
        const float dy = ca.y - cb.y;
        const float rsum = ra + rb;
        return (dx * dx + dy * dy) <= (rsum * rsum);
    }
    if (a_circle != b_circle) {
        const auto* circ = a_circle ? a : b;
        const auto* box = a_circle ? b : a;
        const Vec2 cc = a_circle ? ca : cb;
        const Vec2 sc = a_circle ? sa : sb;
        const float r = circ->col2d_radius * std::max(sc.x, sc.y);
        const Vec2 cp = collider_closest_point(box, nullptr, cc);
        const float dx = cc.x - cp.x;
        const float dy = cc.y - cp.y;
        return (dx * dx + dy * dy) <= (r * r);
    }
    const float hax = a->col2d_size.x * 0.5f * sa.x;
    const float hay = a->col2d_size.y * 0.5f * sa.y;
    const float hbx = b->col2d_size.x * 0.5f * sb.x;
    const float hby = b->col2d_size.y * 0.5f * sb.y;
    return std::fabs(ca.x - cb.x) <= (hax + hbx) && std::fabs(ca.y - cb.y) <= (hay + hby);
}

bool is_collider2d_class(int32_t cid) noexcept {
    return cid == 58 || cid == 60 || cid == 61 || cid == 66 || cid == 68 || cid == 70;
}

std::vector<Vec2> read_vec2_array_arg(proscenia_script_host_t* h, const proscenia_value_t& v) {
    std::vector<Vec2> out;
    if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) {
        const auto* span = static_cast<const ManagedSpanWrapper*>(v.as.ptr);
        if (span->begin && span->length > 0) {
            const auto* pts = static_cast<const Vec2*>(span->begin);
            out.assign(pts, pts + static_cast<size_t>(span->length));
        }
        return out;
    }
    if (v.kind == PROSCENIA_VAL_OBJECT && v.as.obj != PROSCENIA_VM_HANDLE_NULL && h && h->vtable &&
        h->vtable->get_array_data) {
        const void* raw = nullptr;
        size_t len = 0u;
        size_t esz = 0u;
        if (h->vtable->get_array_data(h, v.as.obj, &raw, &len, &esz) == PROSCENIA_SCRIPT_OK &&
            raw && len > 0u && esz == sizeof(Vec2)) {
            const auto* pts = static_cast<const Vec2*>(raw);
            out.assign(pts, pts + len);
        }
    }
    return out;
}

void write_vec2_array_out(proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, uint32_t out_idx,
                          const std::vector<Vec2>& pts, proscenia_vm_class_t cls_vec2,
                          proscenia_value_t* out_res, proscenia_error_buf_t* out_err) {
    if (out_idx < argc && argv[out_idx].kind == PROSCENIA_VAL_PTR && argv[out_idx].as.ptr) {
        auto* wrap = static_cast<BlittableArrayWrapper*>(argv[out_idx].as.ptr);
        wrap->data = pts.empty() ? nullptr : const_cast<Vec2*>(pts.data());
        wrap->size = static_cast<int32_t>(pts.size());
        wrap->update_flags = pts.empty() ? 0 : 1;
        return;
    }
    if (out_idx < argc && argv[out_idx].kind == PROSCENIA_VAL_OBJECT &&
        argv[out_idx].as.obj != PROSCENIA_VM_HANDLE_NULL && h && h->vtable &&
        h->vtable->get_array_data && h->vtable->write_array_data) {
        const void* raw = nullptr;
        size_t len = 0u;
        size_t esz = 0u;
        if (h->vtable->get_array_data(h, argv[out_idx].as.obj, &raw, &len, &esz) ==
                PROSCENIA_SCRIPT_OK &&
            esz == sizeof(Vec2) && len > 0u) {
            const size_t n = std::min(len, pts.size());
            if (n > 0u) {
                (void)h->vtable->write_array_data(h, argv[out_idx].as.obj, 0u, pts.data(),
                                                  n * sizeof(Vec2));
            }
        }
        return;
    }
    if (out_res) {
        out_res->kind = PROSCENIA_VAL_OBJECT;
        out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        if (cls_vec2 != PROSCENIA_VM_HANDLE_NULL && h && h->vtable &&
            h->vtable->create_object_array && h->vtable->write_array_data) {
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object_array(h, cls_vec2, nullptr, pts.size(), &arr, out_err) ==
                    PROSCENIA_SCRIPT_OK &&
                arr != PROSCENIA_VM_HANDLE_NULL) {
                if (!pts.empty()) {
                    (void)h->vtable->write_array_data(h, arr, 0u, pts.data(),
                                                      pts.size() * sizeof(Vec2));
                }
                out_res->as.obj = arr;
            }
        }
    }
}

void resolve_object_out(proscenia_script_host_t* h, const UnityObjectBridge* self,
                        const NativeAssetObject* nat, proscenia_value_t* out_res) {
    if (!out_res) return;
    out_res->kind = PROSCENIA_VAL_OBJECT;
    out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
    if (!h || !h->vtable || !h->vtable->resolve_handle || !self || !nat ||
        !self->is_object_alive(nat) || nat->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
        return;
    }
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    if (h->vtable->resolve_handle(h, nat->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
        out_res->as.obj = obj;
    }
}

const SpriteAtlasExtra* ensure_atlas_decoded_impl(const UnityObjectBridge* self,
                                                    AssetDatabase* assets,
                                                    const NativeAssetObject* nat) {
    if (!self || !nat) return nullptr;
    auto& info = get_state(self).sprite_atlases[nat];
    if (!info.decoded) {
        info.decoded = true;
        if (assets && !nat->file_key.empty() && nat->path_id != 0) {
            if (auto sf_r = assets->load_file(nat->file_key); sf_r && sf_r.value()) {
                if (auto ref = assets->find_object(*sf_r.value(), nat->path_id);
                    ref && ref.value().file) {
                    if (auto parsed = decode_sprite_atlas(
                            ref.value().payload, ref.value().file->file.unity_version,
                            ref.value().file->file.header.big_endian);
                        parsed) {
                        info.is_variant = parsed.value().is_variant;
                        info.tag_utf8 = parsed.value().tag;
                        info.tag_utf16 = utf8_to_utf16_basic(info.tag_utf8);
                        info.packed_sprite_names = parsed.value().packed_sprite_names;
                        info.packed_sprites = parsed.value().packed_sprites;
                    }
                }
            }
        }
    }
    return &info;
}

} // namespace

namespace bridge_detail {

void clear_2d_core_state(const UnityObjectBridge* bridge) {
    core_2d_states().erase(bridge);
}

void erase_2d_core_object(const UnityObjectBridge* bridge, const NativeAssetObject* nat) {
    auto it = core_2d_states().find(bridge);
    if (it == core_2d_states().end()) return;
    auto& st = it->second;
    st.rb2d.erase(nat);
    st.col2d.erase(nat);
    st.mat2d.erase(nat);
    st.sprite_atlases.erase(nat);
}

void set_poly2d_paths(const UnityObjectBridge* bridge, const NativeAssetObject* nat,
                      std::vector<std::vector<Vec2>> paths) {
    if (!bridge || !nat) return;
    get_state(bridge).col2d[nat].paths = std::move(paths);
}

const std::vector<std::vector<Vec2>>* get_poly2d_paths(const UnityObjectBridge* bridge,
                                                       const NativeAssetObject* nat) noexcept {
    if (!bridge || !nat) return nullptr;
    const auto sit = core_2d_states().find(bridge);
    if (sit == core_2d_states().end()) return nullptr;
    const auto cit = sit->second.col2d.find(nat);
    if (cit == sit->second.col2d.end()) return nullptr;
    return &cit->second.paths;
}

} // namespace bridge_detail

void UnityObjectBridge::append_icalls_2d_core(IcallBindingList& out) {
    // =========================================================================
    // 1. Core / Utility non-_Injected gaps
    // =========================================================================

    auto color_try_parse_html = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        bool ok = false;
        uint8_t rgba[4] = {0u, 0u, 0u, 255u};
        if (argc >= 2) {
            const std::string raw = read_str_any(h, argv[0], 128u);
            auto hex_val = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
                if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
                return -1;
            };
            if (!raw.empty() && raw[0] == '#') {
                const size_t n = raw.size() - 1u;
                if (n == 3u || n == 4u) {
                    ok = true;
                    for (size_t i = 0; i < n; ++i) {
                        const int v = hex_val(raw[1u + i]);
                        if (v < 0) {
                            ok = false;
                            break;
                        }
                        rgba[i] = static_cast<uint8_t>((v << 4) | v);
                    }
                    if (n == 3u) rgba[3] = 255u;
                } else if (n == 6u || n == 8u) {
                    ok = true;
                    for (size_t i = 0; i < n / 2u; ++i) {
                        const int hi = hex_val(raw[1u + i * 2u]);
                        const int lo = hex_val(raw[2u + i * 2u]);
                        if (hi < 0 || lo < 0) {
                            ok = false;
                            break;
                        }
                        rgba[i] = static_cast<uint8_t>((hi << 4) | lo);
                    }
                    if (n == 6u) rgba[3] = 255u;
                }
            } else {
                const std::string lo = ab_lower_ascii(raw);
                static const struct {
                    const char* name;
                    uint8_t r, g, b, a;
                } kNamed[] = {
                    {"red", 255u, 0u, 0u, 255u},          {"green", 0u, 128u, 0u, 255u},
                    {"blue", 0u, 0u, 255u, 255u},         {"white", 255u, 255u, 255u, 255u},
                    {"black", 0u, 0u, 0u, 255u},          {"yellow", 255u, 255u, 0u, 255u},
                    {"cyan", 0u, 255u, 255u, 255u},       {"magenta", 255u, 0u, 255u, 255u},
                    {"gray", 128u, 128u, 128u, 255u},     {"grey", 128u, 128u, 128u, 255u},
                    {"clear", 0u, 0u, 0u, 0u},            {"aqua", 0u, 255u, 255u, 255u},
                    {"fuchsia", 255u, 0u, 255u, 255u},    {"lime", 0u, 255u, 0u, 255u},
                    {"maroon", 128u, 0u, 0u, 255u},       {"navy", 0u, 0u, 128u, 255u},
                    {"olive", 128u, 128u, 0u, 255u},      {"orange", 255u, 165u, 0u, 255u},
                    {"purple", 128u, 0u, 128u, 255u},     {"silver", 192u, 192u, 192u, 255u},
                    {"teal", 0u, 128u, 128u, 255u},       {"brown", 165u, 42u, 42u, 255u},
                    {"darkblue", 0u, 0u, 160u, 255u},     {"lightblue", 173u, 216u, 230u, 255u},
                };
                for (const auto& e : kNamed) {
                    if (lo == e.name) {
                        rgba[0] = e.r;
                        rgba[1] = e.g;
                        rgba[2] = e.b;
                        rgba[3] = e.a;
                        ok = true;
                        break;
                    }
                }
            }
            if (ok && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                std::memcpy(argv[1].as.ptr, rgba, sizeof(rgba));
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = ok ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto layer_to_name = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        static const std::string kEmpty;
        const std::string* s = &kEmpty;
        if (self) {
            self->ensure_tag_manager_loaded();
            const int32_t layer = (argc >= 1) ? read_i32(argv[0], -1) : -1;
            if (layer >= 0 && static_cast<size_t>(layer) < self->layer_names_utf8_.size()) {
                s = &self->layer_names_utf8_[static_cast<size_t>(layer)];
            }
        }
        return return_str_or_view(h, *s, out_res, out_err);
    };

    auto name_to_layer = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t layer = -1;
        if (argc >= 1) {
            const std::string name = read_str_any(h, argv[0], 128u);
            if (!name.empty()) {
                if (self) {
                    self->ensure_tag_manager_loaded();
                    for (size_t i = 0; i < self->layer_names_utf8_.size(); ++i) {
                        if (self->layer_names_utf8_[i] == name) {
                            layer = static_cast<int32_t>(i);
                            break;
                        }
                    }
                } else {
                    if (name == "Default") layer = 0;
                    else if (name == "TransparentFX") layer = 1;
                    else if (name == "Ignore Raycast") layer = 2;
                    else if (name == "Water") layer = 4;
                    else if (name == "UI") layer = 5;
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = layer;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto sorting_layer_name_to_id = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t id = 0;
        if (argc >= 1) {
            const std::string name = read_str_any(h, argv[0], 128u);
            if (name == "Default") id = 0;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = id;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto sorting_layer_id_to_name = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        static const std::string kDefault = "Default";
        static const std::string kEmpty;
        const int32_t id = (argc >= 1) ? read_i32(argv[0], 0) : 0;
        return return_str_or_view(h, (id == 0) ? kDefault : kEmpty, out_res, out_err);
    };

    auto sorting_layer_id_to_name_injected =
        [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
           proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        static const std::u16string kDefault16 = u"Default";
        static const std::u16string kEmpty16;
        const int32_t id = (argc >= 1) ? read_i32(argv[0], 0) : 0;
        write_span_u16(argc, argv, 1u, (id == 0) ? kDefault16 : kEmpty16);
        return PROSCENIA_SCRIPT_OK;
    };

    auto sorting_layer_is_valid = [](void*, proscenia_script_host_t*, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        const int32_t id = (argc >= 1) ? read_i32(argv[0], -1) : -1;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (id == 0) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto sorting_layer_get_ids = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        static int32_t kDefaultIds[1] = {0};
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* wrap = static_cast<BlittableArrayWrapper*>(argv[0].as.ptr);
            wrap->data = kDefaultIds;
            wrap->size = 1;
            wrap->update_flags = 1;
            return PROSCENIA_SCRIPT_OK;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && h && h->vtable && h->vtable->create_object_array &&
                h->vtable->write_array_data) {
                const auto cls_i32 = self->resolve_class(h, "mscorlib", "System", "Int32");
                if (cls_i32 != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->create_object_array(h, cls_i32, nullptr, 1u, &arr, out_err) ==
                            PROSCENIA_SCRIPT_OK &&
                        arr != PROSCENIA_VM_HANDLE_NULL) {
                        (void)h->vtable->write_array_data(h, arr, 0u, kDefaultIds,
                                                          sizeof(kDefaultIds));
                        out_res->as.obj = arr;
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto sorting_layer_value_from_name =
        [](void*, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
           proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        (void)h;
        (void)argc;
        (void)argv;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto app_get_unity_version = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                    const proscenia_value_t*, proscenia_value_t* out_res,
                                    proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        static const std::string kEmpty;
        return return_str_or_view(h, self ? self->app_version_utf8_ : kEmpty, out_res, out_err);
    };

    auto mathf_gamma_to_linear = [](void*, proscenia_script_host_t*, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        const float v = (argc >= 1) ? read_f32(argv[0], 0.0f) : 0.0f;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = gamma_to_linear(v);
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto mathf_linear_to_gamma = [](void*, proscenia_script_host_t*, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        const float v = (argc >= 1) ? read_f32(argv[0], 0.0f) : 0.0f;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = linear_to_gamma(v);
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto mathf_float_to_half = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        const float v = (argc >= 1) ? read_f32(argv[0], 0.0f) : 0.0f;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_U32;
            out_res->as.u32 = static_cast<uint32_t>(float_to_half(v));
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto mathf_half_to_float = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        const uint16_t hval =
            (argc >= 1) ? static_cast<uint16_t>(read_i32(argv[0], 0) & 0xFFFF) : 0u;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = half_to_float(hval);
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto mathf_perlin = [](void*, proscenia_script_host_t*, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        const float x = (argc >= 1) ? read_f32(argv[0], 0.0f) : 0.0f;
        const float y = (argc >= 2) ? read_f32(argv[1], 0.0f) : 0.0f;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = perlin_noise_2d(x, y);
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto mathf_perlin_1d = [](void*, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        const float x = (argc >= 1) ? read_f32(argv[0], 0.0f) : 0.0f;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = perlin_noise_2d(x, 0.0f);
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto obj_find_from_iid = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int32_t iid = (argc >= 1) ? read_i32(argv[0], 0) : 0;
        const NativeAssetObject* nat = self ? self->find_by_instance_id(iid) : nullptr;
        resolve_object_out(h, self, nat, out_res);
        return PROSCENIA_SCRIPT_OK;
    };

    auto obj_exists_from_iid = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int32_t iid = (argc >= 1) ? read_i32(argv[0], 0) : 0;
        const NativeAssetObject* nat = self ? self->find_by_instance_id(iid) : nullptr;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (nat && !nat->destroyed) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto gizmos_get_color = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const Color c = self ? get_state(self).gizmos_color : Color{1.0f, 1.0f, 1.0f, 1.0f};
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            std::memcpy(argv[0].as.ptr, &c, sizeof(Color));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC4;
            out_res->as.v4 = {c.r, c.g, c.b, c.a};
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto gizmos_set_color = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 1) return PROSCENIA_SCRIPT_OK;
        if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            std::memcpy(&get_state(self).gizmos_color, argv[0].as.ptr, sizeof(Color));
        } else if (argv[0].kind == PROSCENIA_VAL_VEC4) {
            get_state(self).gizmos_color =
                Color{argv[0].as.v4.x, argv[0].as.v4.y, argv[0].as.v4.z, argv[0].as.v4.w};
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto gizmos_get_matrix = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const Mat4 m = self ? get_state(self).gizmos_matrix : Mat4::identity();
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            std::memcpy(argv[0].as.ptr, m.m.data(), sizeof(float) * 16u);
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto gizmos_set_matrix = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            std::memcpy(get_state(self).gizmos_matrix.m.data(), argv[0].as.ptr,
                        sizeof(float) * 16u);
        }
        return PROSCENIA_SCRIPT_OK;
    };

    // =========================================================================
    // 2. Extended 2D Physics
    // =========================================================================

    auto rb2d_get_rotation = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float deg = 0.0f;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            n && n->owner_go && n->owner_go->transform) {
            deg = z_deg_from_quat(n->owner_go->transform->local_rotation);
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = deg;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_set_rotation = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]));
                n && n->owner_go && n->owner_go->transform) {
                n->owner_go->transform->local_rotation = quat_from_z_deg(read_f32(argv[1], 0.0f));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_get_linear_vel = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        write_vec2(argc, argv, 1u, out_res, n ? n->rb2d_velocity : Vec2{0.0f, 0.0f});
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_set_linear_vel = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->rb2d_velocity = read_vec2(argv[1], n->rb2d_velocity);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_get_linear_damping = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = n ? n->rb2d_drag : 0.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_set_linear_damping = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->rb2d_drag = read_f32(argv[1], 0.0f);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_get_angular_damping = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = n ? n->rb2d_angular_drag : 0.05f;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_set_angular_damping = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t*,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->rb2d_angular_drag = read_f32(argv[1], 0.05f);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_add_torque = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                const auto& extra = get_state(self).rb2d[n];
                const float inv_i = (extra.inertia > 1e-4f) ? (1.0f / extra.inertia) : 1.0f;
                const float torque = read_f32(argv[1], 0.0f);
                const int32_t mode = (argc >= 3) ? read_i32(argv[2], 0) : 0; // 0=Force, 1=Impulse
                const float dt_scale = (mode == 1) ? 1.0f : (1.0f / 50.0f);
                n->rb2d_angular_velocity += torque * inv_i * dt_scale * kRadToDeg;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_add_force_at_pos = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 3) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                const Vec2 f = read_vec2(argv[1]);
                const Vec2 pos = read_vec2(argv[2]);
                const int32_t mode = (argc >= 4) ? read_i32(argv[3], 0) : 0;
                const float dt_scale = (mode == 1) ? 1.0f : (1.0f / 50.0f);
                const float inv_m = (n->rb2d_mass > 1e-4f) ? (1.0f / n->rb2d_mass) : 1.0f;
                n->rb2d_velocity.x += f.x * inv_m * dt_scale;
                n->rb2d_velocity.y += f.y * inv_m * dt_scale;

                const auto& extra = get_state(self).rb2d[n];
                Vec2 wcom = extra.center_of_mass;
                if (n->owner_go && n->owner_go->transform) {
                    const float deg = z_deg_from_quat(n->owner_go->transform->local_rotation);
                    wcom = rotate_vec2_z(wcom, deg);
                    wcom.x += n->owner_go->transform->local_position.x;
                    wcom.y += n->owner_go->transform->local_position.y;
                }
                const float rx = pos.x - wcom.x;
                const float ry = pos.y - wcom.y;
                const float torque = rx * f.y - ry * f.x;
                const float inv_i = (extra.inertia > 1e-4f) ? (1.0f / extra.inertia) : 1.0f;
                n->rb2d_angular_velocity += torque * inv_i * dt_scale * kRadToDeg;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_add_relative_force = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                Vec2 f = read_vec2(argv[1]);
                if (n->owner_go && n->owner_go->transform) {
                    const float deg = z_deg_from_quat(n->owner_go->transform->local_rotation);
                    f = rotate_vec2_z(f, deg);
                }
                const float inv_m = (n->rb2d_mass > 1e-4f) ? (1.0f / n->rb2d_mass) : 1.0f;
                const int32_t mode = (argc >= 3) ? read_i32(argv[2], 0) : 0;
                const float dt_scale = (mode == 1) ? 1.0f : (1.0f / 50.0f);
                n->rb2d_velocity.x += f.x * inv_m * dt_scale;
                n->rb2d_velocity.y += f.y * inv_m * dt_scale;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_overlap_point = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool hit = false;
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
                n && n->owner_go) {
                const Vec2 pt = read_vec2(argv[1]);
                const auto& m = get_state(self).col2d;
                for (const auto* c : n->owner_go->components) {
                    if (c && is_collider2d_class(c->class_id) && !c->destroyed && c->enabled) {
                        const auto it = m.find(c);
                        const auto* paths = (it != m.end()) ? &it->second.paths : nullptr;
                        if (collider_overlap_point(c, paths, pt)) {
                            hit = true;
                            break;
                        }
                    }
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = hit ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_get_cd_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t v = 0;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).rb2d;
            if (auto it = m.find(n); it != m.end()) v = it->second.collision_detection_mode;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = v;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_set_cd_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                get_state(self).rb2d[n].collision_detection_mode = read_i32(argv[1], 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_get_interp = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t v = 0;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).rb2d;
            if (auto it = m.find(n); it != m.end()) v = it->second.interpolation;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = v;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_set_interp = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                get_state(self).rb2d[n].interpolation = read_i32(argv[1], 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_get_sleep_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t v = 1;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).rb2d;
            if (auto it = m.find(n); it != m.end()) v = it->second.sleep_mode;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = v;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_set_sleep_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                get_state(self).rb2d[n].sleep_mode = read_i32(argv[1], 1);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_get_world_com = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec2 wcom{0.0f, 0.0f};
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).rb2d;
            if (auto it = m.find(n); it != m.end()) wcom = it->second.center_of_mass;
            if (n->owner_go && n->owner_go->transform) {
                const float deg = z_deg_from_quat(n->owner_go->transform->local_rotation);
                wcom = rotate_vec2_z(wcom, deg);
                wcom.x += n->owner_go->transform->local_position.x;
                wcom.y += n->owner_go->transform->local_position.y;
            }
        }
        write_vec2(argc, argv, 1u, out_res, wcom);
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_get_com = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec2 com{0.0f, 0.0f};
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).rb2d;
            if (auto it = m.find(n); it != m.end()) com = it->second.center_of_mass;
        }
        write_vec2(argc, argv, 1u, out_res, com);
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_set_com = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                get_state(self).rb2d[n].center_of_mass = read_vec2(argv[1]);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_get_inertia = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float v = 1.0f;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).rb2d;
            if (auto it = m.find(n); it != m.end()) v = it->second.inertia;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = v;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_set_inertia = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                get_state(self).rb2d[n].inertia = read_f32(argv[1], 1.0f);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_get_use_auto_mass = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool v = false;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).rb2d;
            if (auto it = m.find(n); it != m.end()) v = it->second.use_auto_mass;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = v ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_set_use_auto_mass = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                get_state(self).rb2d[n].use_auto_mass = (read_i32(argv[1], 0) != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_get_shared_material = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const NativeAssetObject* mat = nullptr;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).rb2d;
            if (auto it = m.find(n); it != m.end()) mat = it->second.shared_material;
        }
        resolve_object_out(h, self, mat, out_res);
        return PROSCENIA_SCRIPT_OK;
    };

    auto rb2d_set_shared_material = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t*,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                get_state(self).rb2d[n].shared_material =
                    self->find_native(extract_native_ptr(h, argv[1]));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    // Collider2D
    auto col2d_get_attached_rb_injected =
        [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
           proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const NativeAssetObject* rb = nullptr;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            n && n->owner_go) {
            for (const auto* c : n->owner_go->components) {
                if (c && c->class_id == 50 && !c->destroyed) {
                    rb = c;
                    break;
                }
            }
        }
        resolve_object_out(h, self, rb, out_res);
        return PROSCENIA_SCRIPT_OK;
    };

    auto col2d_overlap_point = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool hit = false;
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                const auto& m = get_state(self).col2d;
                const auto it = m.find(n);
                const auto* paths = (it != m.end()) ? &it->second.paths : nullptr;
                hit = collider_overlap_point(n, paths, read_vec2(argv[1]));
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = hit ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto col2d_closest_point = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const Vec2 pt = (argc >= 2) ? read_vec2(argv[1]) : Vec2{0.0f, 0.0f};
        Vec2 res = pt;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).col2d;
            const auto it = m.find(n);
            const auto* paths = (it != m.end()) ? &it->second.paths : nullptr;
            res = collider_closest_point(n, paths, pt);
        }
        write_vec2(argc, argv, 2u, out_res, res);
        return PROSCENIA_SCRIPT_OK;
    };

    auto col2d_is_touching = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool touching = false;
        if (self && argc >= 2) {
            const auto* a = self->find_native(extract_native_ptr(h, argv[0]));
            const auto* b = self->find_native(extract_native_ptr(h, argv[1]));
            touching = colliders_touching(a, b);
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = touching ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto col2d_is_touching_layers = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool touching = false;
        if (self && argc >= 1) {
            const int32_t mask = (argc >= 2) ? read_i32(argv[1], -1) : -1;
            const auto* a = self->find_native(extract_native_ptr(h, argv[0]));
            if (a && !a->destroyed) {
                const uint32_t umask = static_cast<uint32_t>(mask);
                for (const auto& up : self->objects_) {
                    const auto* b = up.get();
                    if (!b || b == a || b->destroyed || !b->enabled ||
                        !is_collider2d_class(b->class_id)) {
                        continue;
                    }
                    if (a->owner_go && b->owner_go == a->owner_go) continue;
                    const uint32_t layer = b->owner_go ? b->owner_go->layer : 0u;
                    if (layer < 32u && ((umask & (1u << layer)) != 0u) &&
                        colliders_touching(a, b)) {
                        touching = true;
                        break;
                    }
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = touching ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto col2d_get_shared_material = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const NativeAssetObject* mat = nullptr;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).col2d;
            if (auto it = m.find(n); it != m.end()) mat = it->second.shared_material;
        }
        resolve_object_out(h, self, mat, out_res);
        return PROSCENIA_SCRIPT_OK;
    };

    auto col2d_set_shared_material = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t*,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                get_state(self).col2d[n].shared_material =
                    self->find_native(extract_native_ptr(h, argv[1]));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto col2d_get_density = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float v = 1.0f;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).col2d;
            if (auto it = m.find(n); it != m.end()) v = it->second.density;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = v;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto col2d_set_density = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                get_state(self).col2d[n].density = read_f32(argv[1], 1.0f);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto col2d_get_shape_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t count = 1;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            if (n->class_id == 60 || n->class_id == 66) { // Polygon / Composite
                const auto& m = get_state(self).col2d;
                if (auto it = m.find(n); it != m.end() && !it->second.paths.empty()) {
                    count = static_cast<int32_t>(it->second.paths.size());
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = count;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto col2d_get_bounciness = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float v = 0.0f;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& st = get_state(self);
            if (auto it = st.col2d.find(n);
                it != st.col2d.end() && it->second.shared_material &&
                self->is_object_alive(it->second.shared_material)) {
                if (auto mit = st.mat2d.find(it->second.shared_material); mit != st.mat2d.end()) {
                    v = mit->second.bounciness;
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = v;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto col2d_get_friction = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float v = 0.4f;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& st = get_state(self);
            if (auto it = st.col2d.find(n);
                it != st.col2d.end() && it->second.shared_material &&
                self->is_object_alive(it->second.shared_material)) {
                if (auto mit = st.mat2d.find(it->second.shared_material); mit != st.mat2d.end()) {
                    v = mit->second.friction;
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = v;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    // CapsuleCollider2D
    auto cap2d_get_size = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        write_vec2(argc, argv, 1u, out_res, n ? n->col2d_size : Vec2{0.5f, 1.0f});
        return PROSCENIA_SCRIPT_OK;
    };

    auto cap2d_set_size = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->col2d_size = read_vec2(argv[1], n->col2d_size);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto cap2d_get_dir = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t v = 0;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).col2d;
            if (auto it = m.find(n); it != m.end()) v = it->second.capsule_direction;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = v;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto cap2d_set_dir = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                get_state(self).col2d[n].capsule_direction = read_i32(argv[1], 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    // PolygonCollider2D
    auto poly2d_get_path_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t count = 0;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).col2d;
            if (auto it = m.find(n); it != m.end()) {
                count = static_cast<int32_t>(it->second.paths.size());
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = count;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto poly2d_set_path_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                const int32_t count = std::max(0, read_i32(argv[1], 0));
                get_state(self).col2d[n].paths.resize(static_cast<size_t>(count));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto poly2d_get_points = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        static const std::vector<Vec2> kEmpty;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const std::vector<Vec2>* pts = &kEmpty;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).col2d;
            if (auto it = m.find(n); it != m.end() && !it->second.paths.empty()) {
                pts = &it->second.paths[0];
            }
        }
        proscenia_vm_class_t cls_vec2 = PROSCENIA_VM_HANDLE_NULL;
        if (self && h) {
            cls_vec2 = self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Vector2");
            if (cls_vec2 == PROSCENIA_VM_HANDLE_NULL) {
                cls_vec2 = self->resolve_class(h, "UnityEngine", "UnityEngine", "Vector2");
            }
        }
        write_vec2_array_out(h, argc, argv, 1u, *pts, cls_vec2, out_res, out_err);
        return PROSCENIA_SCRIPT_OK;
    };

    auto poly2d_set_points = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                auto& paths = get_state(self).col2d[n].paths;
                if (paths.empty()) paths.resize(1u);
                paths[0] = read_vec2_array_arg(h, argv[1]);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto poly2d_total_point_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        size_t total = 0u;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).col2d;
            if (auto it = m.find(n); it != m.end()) {
                for (const auto& p : it->second.paths) total += p.size();
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = static_cast<int32_t>(total);
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto poly2d_get_path = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        static const std::vector<Vec2> kEmpty;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const std::vector<Vec2>* pts = &kEmpty;
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                const int32_t idx = read_i32(argv[1], -1);
                const auto& m = get_state(self).col2d;
                if (auto it = m.find(n); it != m.end() && idx >= 0 &&
                    static_cast<size_t>(idx) < it->second.paths.size()) {
                    pts = &it->second.paths[static_cast<size_t>(idx)];
                }
            }
        }
        proscenia_vm_class_t cls_vec2 = PROSCENIA_VM_HANDLE_NULL;
        if (self && h) {
            cls_vec2 = self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Vector2");
            if (cls_vec2 == PROSCENIA_VM_HANDLE_NULL) {
                cls_vec2 = self->resolve_class(h, "UnityEngine", "UnityEngine", "Vector2");
            }
        }
        write_vec2_array_out(h, argc, argv, 2u, *pts, cls_vec2, out_res, out_err);
        return PROSCENIA_SCRIPT_OK;
    };

    auto poly2d_set_path = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 3) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                const int32_t idx = read_i32(argv[1], -1);
                if (idx >= 0) {
                    auto& paths = get_state(self).col2d[n].paths;
                    const size_t uidx = static_cast<size_t>(idx);
                    if (uidx >= paths.size()) paths.resize(uidx + 1u);
                    paths[uidx] = read_vec2_array_arg(h, argv[2]);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    // EdgeCollider2D
    auto edge2d_get_point_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        size_t count = 0u;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).col2d;
            if (auto it = m.find(n); it != m.end() && !it->second.paths.empty()) {
                count = it->second.paths[0].size();
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = static_cast<int32_t>(count);
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto edge2d_get_edge_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        size_t edges = 0u;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).col2d;
            if (auto it = m.find(n); it != m.end() && !it->second.paths.empty() &&
                it->second.paths[0].size() > 1u) {
                edges = it->second.paths[0].size() - 1u;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = static_cast<int32_t>(edges);
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto edge2d_get_radius = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float v = 0.0f;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).col2d;
            if (auto it = m.find(n); it != m.end()) v = it->second.edge_radius;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = v;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto edge2d_set_radius = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                get_state(self).col2d[n].edge_radius = std::max(0.0f, read_f32(argv[1], 0.0f));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    // CompositeCollider2D
    auto comp2d_get_geom_type = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t v = 0;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).col2d;
            if (auto it = m.find(n); it != m.end()) v = it->second.composite_geometry_type;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = v;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto comp2d_set_geom_type = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t*,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                get_state(self).col2d[n].composite_geometry_type = read_i32(argv[1], 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto comp2d_get_path_point_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t count = 0;
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                const int32_t idx = read_i32(argv[1], -1);
                const auto& m = get_state(self).col2d;
                if (auto it = m.find(n); it != m.end() && idx >= 0 &&
                    static_cast<size_t>(idx) < it->second.paths.size()) {
                    count = static_cast<int32_t>(it->second.paths[static_cast<size_t>(idx)].size());
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = count;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto comp2d_get_path_array = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t written = 0;
        if (self && argc >= 3) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                const int32_t idx = read_i32(argv[1], -1);
                const auto& m = get_state(self).col2d;
                if (auto it = m.find(n); it != m.end() && idx >= 0 &&
                    static_cast<size_t>(idx) < it->second.paths.size()) {
                    const auto& pts = it->second.paths[static_cast<size_t>(idx)];
                    if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                        auto* wrap = static_cast<BlittableArrayWrapper*>(argv[2].as.ptr);
                        wrap->data = pts.empty() ? nullptr : const_cast<Vec2*>(pts.data());
                        wrap->size = static_cast<int32_t>(pts.size());
                        wrap->update_flags = pts.empty() ? 0 : 1;
                        written = static_cast<int32_t>(pts.size());
                    } else if (argv[2].kind == PROSCENIA_VAL_OBJECT &&
                               argv[2].as.obj != PROSCENIA_VM_HANDLE_NULL && h && h->vtable &&
                               h->vtable->get_array_data && h->vtable->write_array_data) {
                        const void* raw = nullptr;
                        size_t len = 0u;
                        size_t esz = 0u;
                        if (h->vtable->get_array_data(h, argv[2].as.obj, &raw, &len, &esz) ==
                                PROSCENIA_SCRIPT_OK &&
                            esz == sizeof(Vec2) && len > 0u) {
                            const size_t ncpy = std::min(len, pts.size());
                            if (ncpy > 0u) {
                                (void)h->vtable->write_array_data(h, argv[2].as.obj, 0u, pts.data(),
                                                                  ncpy * sizeof(Vec2));
                            }
                            written = static_cast<int32_t>(ncpy);
                        }
                    }
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = written;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto comp2d_ret_zero = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    // PhysicsMaterial2D
    auto physmat2d_create = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_OBJECT ||
            argv[0].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        const std::string name = (argc >= 2) ? read_str_any(h, argv[1], 256u) : std::string{};
        NativeAssetObject* nat = self->attach_native(h, argv[0].as.obj, 62, name);
        if (nat) {
            (void)get_state(self).mat2d[nat];
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto physmat2d_get_bounce = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float v = 0.0f;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).mat2d;
            if (auto it = m.find(n); it != m.end()) v = it->second.bounciness;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = v;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto physmat2d_set_bounce = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t*,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                get_state(self).mat2d[n].bounciness = read_f32(argv[1], 0.0f);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto physmat2d_get_friction = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float v = 0.4f;
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            const auto& m = get_state(self).mat2d;
            if (auto it = m.find(n); it != m.end()) v = it->second.friction;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = v;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto physmat2d_set_friction = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                get_state(self).mat2d[n].friction = read_f32(argv[1], 0.4f);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    // =========================================================================
    // 3. 2D SpriteAtlas
    // =========================================================================

    auto atlas_get_is_variant = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const auto* info = self ? ensure_atlas_decoded_impl(self, self->assets_, n) : nullptr;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (info && info->is_variant) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto atlas_get_tag = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        static const std::string kEmpty;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const auto* info = self ? ensure_atlas_decoded_impl(self, self->assets_, n) : nullptr;
        return return_str_or_view(h, info ? info->tag_utf8 : kEmpty, out_res, out_err);
    };

    auto atlas_get_tag_injected = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        static const std::u16string kEmpty16;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const auto* info = self ? ensure_atlas_decoded_impl(self, self->assets_, n) : nullptr;
        write_span_u16(argc, argv, 1u, info ? info->tag_utf16 : kEmpty16);
        return PROSCENIA_SCRIPT_OK;
    };

    auto atlas_get_sprite_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const auto* info = self ? ensure_atlas_decoded_impl(self, self->assets_, n) : nullptr;
        int32_t count = 0;
        if (info) {
            count = static_cast<int32_t>(
                std::max(info->packed_sprite_names.size(), info->packed_sprites.size()));
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = count;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto atlas_can_bind_to = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool can = false;
        if (self && argc >= 2) {
            const auto* atlas = self->find_native(extract_native_ptr(h, argv[0]));
            const auto* sprite = self->find_native(extract_native_ptr(h, argv[1]));
            if (atlas && sprite && sprite->class_id == 213) {
                const auto* info = ensure_atlas_decoded_impl(self, self->assets_, atlas);
                if (info) {
                    for (const auto& nm : info->packed_sprite_names) {
                        if (nm == sprite->name_utf8) {
                            can = true;
                            break;
                        }
                    }
                    if (!can && sprite->path_id != 0) {
                        for (const auto& pp : info->packed_sprites) {
                            if (pp.path_id == sprite->path_id) {
                                can = true;
                                break;
                            }
                        }
                    }
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = can ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto atlas_get_sprite = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const NativeAssetObject* found = nullptr;
        if (self && argc >= 2) {
            const auto* atlas = self->find_native(extract_native_ptr(h, argv[0]));
            const std::string want = read_str_any(h, argv[1], 256u);
            if (atlas && !want.empty()) {
                const auto* info = ensure_atlas_decoded_impl(self, self->assets_, atlas);
                if (info) {
                    for (size_t i = 0; i < info->packed_sprite_names.size(); ++i) {
                        if (info->packed_sprite_names[i] == want) {
                            const int64_t want_pid = (i < info->packed_sprites.size())
                                                         ? info->packed_sprites[i].path_id
                                                         : 0;
                            for (const auto& up : self->objects_) {
                                if (!up || up->destroyed || up->class_id != 213) continue;
                                if ((want_pid != 0 && up->path_id == want_pid) ||
                                    up->name_utf8 == want) {
                                    found = up.get();
                                    break;
                                }
                            }
                            break;
                        }
                    }
                }
            }
        }
        resolve_object_out(h, self, found, out_res);
        return PROSCENIA_SCRIPT_OK;
    };

    // The C11 script ABI does not expose a generic managed reference-array element setter,
    // so GetSprites* safely returns 0 without mutating caller-owned VM object slots.
    auto atlas_get_sprites_noop = [](void*, proscenia_script_host_t*, uint32_t,
                                     const proscenia_value_t*, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    const IcallBindingList::Entry entries[] = {
        // --- Group 1: Core / Utility non-_Injected gaps ---
        {"UnityEngine.ColorUtility::DoTryParseHtmlColor", color_try_parse_html},
        {"UnityEngine.LayerMask::LayerToName", layer_to_name},
        {"UnityEngine.LayerMask::NameToLayer", name_to_layer},
        {"UnityEngine.SortingLayer::NameToID", sorting_layer_name_to_id},
        {"UnityEngine.SortingLayer::NameToID_Injected", sorting_layer_name_to_id},
        {"UnityEngine.SortingLayer::IDToName", sorting_layer_id_to_name},
        {"UnityEngine.SortingLayer::IDToName_Injected", sorting_layer_id_to_name_injected},
        {"UnityEngine.SortingLayer::IsValid", sorting_layer_is_valid},
        {"UnityEngine.SortingLayer::GetSortingLayerIDsInternal", sorting_layer_get_ids},
        {"UnityEngine.SortingLayer::GetLayerValueFromName", sorting_layer_value_from_name},
        {"UnityEngine.SortingLayer::GetLayerValueFromName_Injected", sorting_layer_value_from_name},
        {"UnityEngine.Application::OpenURL", tr_noop},
        {"UnityEngine.Application::get_unityVersion", app_get_unity_version},
        {"UnityEngine.Mathf::GammaToLinearSpace", mathf_gamma_to_linear},
        {"UnityEngine.Mathf::LinearToGammaSpace", mathf_linear_to_gamma},
        {"UnityEngine.Mathf::FloatToHalf", mathf_float_to_half},
        {"UnityEngine.Mathf::HalfToFloat", mathf_half_to_float},
        {"UnityEngine.Mathf::PerlinNoise", mathf_perlin},
        {"UnityEngine.Mathf::PerlinNoise1D", mathf_perlin_1d},
        {"UnityEngine.Object::FindObjectFromInstanceID", obj_find_from_iid},
        {"UnityEngine.Object::DoesObjectWithInstanceIDExist", obj_exists_from_iid},
        {"UnityEngine.Object::ForceLoadFromInstanceID", obj_find_from_iid},
        {"UnityEngine.Gizmos::DrawLine", tr_noop},
        {"UnityEngine.Gizmos::DrawLine_Injected", tr_noop},
        {"UnityEngine.Gizmos::DrawWireSphere", tr_noop},
        {"UnityEngine.Gizmos::DrawWireSphere_Injected", tr_noop},
        {"UnityEngine.Gizmos::DrawSphere", tr_noop},
        {"UnityEngine.Gizmos::DrawSphere_Injected", tr_noop},
        {"UnityEngine.Gizmos::DrawWireCube", tr_noop},
        {"UnityEngine.Gizmos::DrawWireCube_Injected", tr_noop},
        {"UnityEngine.Gizmos::DrawCube", tr_noop},
        {"UnityEngine.Gizmos::DrawCube_Injected", tr_noop},
        {"UnityEngine.Gizmos::DrawRay", tr_noop},
        {"UnityEngine.Gizmos::DrawRay_Injected", tr_noop},
        {"UnityEngine.Gizmos::DrawIcon", tr_noop},
        {"UnityEngine.Gizmos::DrawIcon_Injected", tr_noop},
        {"UnityEngine.Gizmos::get_color", gizmos_get_color},
        {"UnityEngine.Gizmos::get_color_Injected", gizmos_get_color},
        {"UnityEngine.Gizmos::set_color", gizmos_set_color},
        {"UnityEngine.Gizmos::set_color_Injected", gizmos_set_color},
        {"UnityEngine.Gizmos::get_matrix", gizmos_get_matrix},
        {"UnityEngine.Gizmos::get_matrix_Injected", gizmos_get_matrix},
        {"UnityEngine.Gizmos::set_matrix", gizmos_set_matrix},
        {"UnityEngine.Gizmos::set_matrix_Injected", gizmos_set_matrix},

        // --- Group 2: Extended 2D Physics ---
        {"UnityEngine.Rigidbody2D::get_rotation", rb2d_get_rotation},
        {"UnityEngine.Rigidbody2D::get_rotation_Injected", rb2d_get_rotation},
        {"UnityEngine.Rigidbody2D::set_rotation", rb2d_set_rotation},
        {"UnityEngine.Rigidbody2D::set_rotation_Injected", rb2d_set_rotation},
        {"UnityEngine.Rigidbody2D::MoveRotation", rb2d_set_rotation},
        {"UnityEngine.Rigidbody2D::MoveRotation_Injected", rb2d_set_rotation},
        {"UnityEngine.Rigidbody2D::get_linearVelocity", rb2d_get_linear_vel},
        {"UnityEngine.Rigidbody2D::get_linearVelocity_Injected", rb2d_get_linear_vel},
        {"UnityEngine.Rigidbody2D::set_linearVelocity", rb2d_set_linear_vel},
        {"UnityEngine.Rigidbody2D::set_linearVelocity_Injected", rb2d_set_linear_vel},
        {"UnityEngine.Rigidbody2D::get_linearDamping", rb2d_get_linear_damping},
        {"UnityEngine.Rigidbody2D::get_linearDamping_Injected", rb2d_get_linear_damping},
        {"UnityEngine.Rigidbody2D::set_linearDamping", rb2d_set_linear_damping},
        {"UnityEngine.Rigidbody2D::set_linearDamping_Injected", rb2d_set_linear_damping},
        {"UnityEngine.Rigidbody2D::get_angularDamping", rb2d_get_angular_damping},
        {"UnityEngine.Rigidbody2D::get_angularDamping_Injected", rb2d_get_angular_damping},
        {"UnityEngine.Rigidbody2D::set_angularDamping", rb2d_set_angular_damping},
        {"UnityEngine.Rigidbody2D::set_angularDamping_Injected", rb2d_set_angular_damping},
        {"UnityEngine.Rigidbody2D::AddTorque", rb2d_add_torque},
        {"UnityEngine.Rigidbody2D::AddTorque_Injected", rb2d_add_torque},
        {"UnityEngine.Rigidbody2D::AddForceAtPosition", rb2d_add_force_at_pos},
        {"UnityEngine.Rigidbody2D::AddForceAtPosition_Injected", rb2d_add_force_at_pos},
        {"UnityEngine.Rigidbody2D::AddRelativeForce", rb2d_add_relative_force},
        {"UnityEngine.Rigidbody2D::AddRelativeForce_Injected", rb2d_add_relative_force},
        {"UnityEngine.Rigidbody2D::OverlapPoint", rb2d_overlap_point},
        {"UnityEngine.Rigidbody2D::OverlapPoint_Injected", rb2d_overlap_point},
        {"UnityEngine.Rigidbody2D::get_collisionDetectionMode", rb2d_get_cd_mode},
        {"UnityEngine.Rigidbody2D::get_collisionDetectionMode_Injected", rb2d_get_cd_mode},
        {"UnityEngine.Rigidbody2D::set_collisionDetectionMode", rb2d_set_cd_mode},
        {"UnityEngine.Rigidbody2D::set_collisionDetectionMode_Injected", rb2d_set_cd_mode},
        {"UnityEngine.Rigidbody2D::get_interpolation", rb2d_get_interp},
        {"UnityEngine.Rigidbody2D::get_interpolation_Injected", rb2d_get_interp},
        {"UnityEngine.Rigidbody2D::set_interpolation", rb2d_set_interp},
        {"UnityEngine.Rigidbody2D::set_interpolation_Injected", rb2d_set_interp},
        {"UnityEngine.Rigidbody2D::get_sleepMode", rb2d_get_sleep_mode},
        {"UnityEngine.Rigidbody2D::get_sleepMode_Injected", rb2d_get_sleep_mode},
        {"UnityEngine.Rigidbody2D::set_sleepMode", rb2d_set_sleep_mode},
        {"UnityEngine.Rigidbody2D::set_sleepMode_Injected", rb2d_set_sleep_mode},
        {"UnityEngine.Rigidbody2D::get_worldCenterOfMass", rb2d_get_world_com},
        {"UnityEngine.Rigidbody2D::get_worldCenterOfMass_Injected", rb2d_get_world_com},
        {"UnityEngine.Rigidbody2D::get_centerOfMass", rb2d_get_com},
        {"UnityEngine.Rigidbody2D::get_centerOfMass_Injected", rb2d_get_com},
        {"UnityEngine.Rigidbody2D::set_centerOfMass", rb2d_set_com},
        {"UnityEngine.Rigidbody2D::set_centerOfMass_Injected", rb2d_set_com},
        {"UnityEngine.Rigidbody2D::get_inertia", rb2d_get_inertia},
        {"UnityEngine.Rigidbody2D::get_inertia_Injected", rb2d_get_inertia},
        {"UnityEngine.Rigidbody2D::set_inertia", rb2d_set_inertia},
        {"UnityEngine.Rigidbody2D::set_inertia_Injected", rb2d_set_inertia},
        {"UnityEngine.Rigidbody2D::get_useAutoMass", rb2d_get_use_auto_mass},
        {"UnityEngine.Rigidbody2D::get_useAutoMass_Injected", rb2d_get_use_auto_mass},
        {"UnityEngine.Rigidbody2D::set_useAutoMass", rb2d_set_use_auto_mass},
        {"UnityEngine.Rigidbody2D::set_useAutoMass_Injected", rb2d_set_use_auto_mass},
        {"UnityEngine.Rigidbody2D::get_sharedMaterial", rb2d_get_shared_material},
        {"UnityEngine.Rigidbody2D::get_sharedMaterial_Injected", rb2d_get_shared_material},
        {"UnityEngine.Rigidbody2D::set_sharedMaterial", rb2d_set_shared_material},
        {"UnityEngine.Rigidbody2D::set_sharedMaterial_Injected", rb2d_set_shared_material},

        {"UnityEngine.Collider2D::get_attachedRigidbody_Injected", col2d_get_attached_rb_injected},
        {"UnityEngine.Collider2D::OverlapPoint", col2d_overlap_point},
        {"UnityEngine.Collider2D::OverlapPoint_Injected", col2d_overlap_point},
        {"UnityEngine.Collider2D::ClosestPoint", col2d_closest_point},
        {"UnityEngine.Collider2D::ClosestPoint_Injected", col2d_closest_point},
        {"UnityEngine.Collider2D::IsTouching", col2d_is_touching},
        {"UnityEngine.Collider2D::IsTouching_Injected", col2d_is_touching},
        {"UnityEngine.Collider2D::IsTouchingLayers", col2d_is_touching_layers},
        {"UnityEngine.Collider2D::IsTouchingLayers_Injected", col2d_is_touching_layers},
        {"UnityEngine.Collider2D::get_sharedMaterial", col2d_get_shared_material},
        {"UnityEngine.Collider2D::get_sharedMaterial_Injected", col2d_get_shared_material},
        {"UnityEngine.Collider2D::set_sharedMaterial", col2d_set_shared_material},
        {"UnityEngine.Collider2D::set_sharedMaterial_Injected", col2d_set_shared_material},
        {"UnityEngine.Collider2D::get_density", col2d_get_density},
        {"UnityEngine.Collider2D::get_density_Injected", col2d_get_density},
        {"UnityEngine.Collider2D::set_density", col2d_set_density},
        {"UnityEngine.Collider2D::set_density_Injected", col2d_set_density},
        {"UnityEngine.Collider2D::get_shapeCount", col2d_get_shape_count},
        {"UnityEngine.Collider2D::get_shapeCount_Injected", col2d_get_shape_count},
        {"UnityEngine.Collider2D::get_bounciness", col2d_get_bounciness},
        {"UnityEngine.Collider2D::get_bounciness_Injected", col2d_get_bounciness},
        {"UnityEngine.Collider2D::get_friction", col2d_get_friction},
        {"UnityEngine.Collider2D::get_friction_Injected", col2d_get_friction},

        {"UnityEngine.CapsuleCollider2D::get_size", cap2d_get_size},
        {"UnityEngine.CapsuleCollider2D::get_size_Injected", cap2d_get_size},
        {"UnityEngine.CapsuleCollider2D::set_size", cap2d_set_size},
        {"UnityEngine.CapsuleCollider2D::set_size_Injected", cap2d_set_size},
        {"UnityEngine.CapsuleCollider2D::get_direction", cap2d_get_dir},
        {"UnityEngine.CapsuleCollider2D::get_direction_Injected", cap2d_get_dir},
        {"UnityEngine.CapsuleCollider2D::set_direction", cap2d_set_dir},
        {"UnityEngine.CapsuleCollider2D::set_direction_Injected", cap2d_set_dir},

        {"UnityEngine.PolygonCollider2D::get_pathCount", poly2d_get_path_count},
        {"UnityEngine.PolygonCollider2D::get_pathCount_Injected", poly2d_get_path_count},
        {"UnityEngine.PolygonCollider2D::set_pathCount", poly2d_set_path_count},
        {"UnityEngine.PolygonCollider2D::set_pathCount_Injected", poly2d_set_path_count},
        {"UnityEngine.PolygonCollider2D::get_points", poly2d_get_points},
        {"UnityEngine.PolygonCollider2D::get_points_Injected", poly2d_get_points},
        {"UnityEngine.PolygonCollider2D::set_points", poly2d_set_points},
        {"UnityEngine.PolygonCollider2D::set_points_Injected", poly2d_set_points},
        {"UnityEngine.PolygonCollider2D::GetTotalPointCount", poly2d_total_point_count},
        {"UnityEngine.PolygonCollider2D::GetTotalPointCount_Injected", poly2d_total_point_count},
        {"UnityEngine.PolygonCollider2D::GetPath_Internal", poly2d_get_path},
        {"UnityEngine.PolygonCollider2D::GetPath_Internal_Injected", poly2d_get_path},
        {"UnityEngine.PolygonCollider2D::SetPath_Internal", poly2d_set_path},
        {"UnityEngine.PolygonCollider2D::SetPath_Internal_Injected", poly2d_set_path},

        {"UnityEngine.EdgeCollider2D::get_points", poly2d_get_points},
        {"UnityEngine.EdgeCollider2D::get_points_Injected", poly2d_get_points},
        {"UnityEngine.EdgeCollider2D::set_points", poly2d_set_points},
        {"UnityEngine.EdgeCollider2D::set_points_Injected", poly2d_set_points},
        {"UnityEngine.EdgeCollider2D::get_pointCount", edge2d_get_point_count},
        {"UnityEngine.EdgeCollider2D::get_pointCount_Injected", edge2d_get_point_count},
        {"UnityEngine.EdgeCollider2D::get_edgeCount", edge2d_get_edge_count},
        {"UnityEngine.EdgeCollider2D::get_edgeCount_Injected", edge2d_get_edge_count},
        {"UnityEngine.EdgeCollider2D::get_edgeRadius", edge2d_get_radius},
        {"UnityEngine.EdgeCollider2D::get_edgeRadius_Injected", edge2d_get_radius},
        {"UnityEngine.EdgeCollider2D::set_edgeRadius", edge2d_set_radius},
        {"UnityEngine.EdgeCollider2D::set_edgeRadius_Injected", edge2d_set_radius},

        {"UnityEngine.CompositeCollider2D::get_geometryType", comp2d_get_geom_type},
        {"UnityEngine.CompositeCollider2D::get_geometryType_Injected", comp2d_get_geom_type},
        {"UnityEngine.CompositeCollider2D::set_geometryType", comp2d_set_geom_type},
        {"UnityEngine.CompositeCollider2D::set_geometryType_Injected", comp2d_set_geom_type},
        {"UnityEngine.CompositeCollider2D::get_pathCount", poly2d_get_path_count},
        {"UnityEngine.CompositeCollider2D::get_pathCount_Injected", poly2d_get_path_count},
        {"UnityEngine.CompositeCollider2D::get_pointCount", poly2d_total_point_count},
        {"UnityEngine.CompositeCollider2D::get_pointCount_Injected", poly2d_total_point_count},
        {"UnityEngine.CompositeCollider2D::GenerateGeometry", tr_noop},
        {"UnityEngine.CompositeCollider2D::GenerateGeometry_Injected", tr_noop},
        {"UnityEngine.CompositeCollider2D::GetPathPointCount", comp2d_get_path_point_count},
        {"UnityEngine.CompositeCollider2D::GetPathPointCount_Injected",
         comp2d_get_path_point_count},
        {"UnityEngine.CompositeCollider2D::GetPathArray_Internal", comp2d_get_path_array},
        {"UnityEngine.CompositeCollider2D::GetPathArray_Internal_Injected", comp2d_get_path_array},
        {"UnityEngine.CompositeCollider2D::GetPathList_Internal", comp2d_ret_zero},
        {"UnityEngine.CompositeCollider2D::GetPathList_Internal_Injected", comp2d_ret_zero},

        {"UnityEngine.PhysicsMaterial2D::Internal_Create", physmat2d_create},
        {"UnityEngine.PhysicsMaterial2D::get_bounciness", physmat2d_get_bounce},
        {"UnityEngine.PhysicsMaterial2D::get_bounciness_Injected", physmat2d_get_bounce},
        {"UnityEngine.PhysicsMaterial2D::set_bounciness", physmat2d_set_bounce},
        {"UnityEngine.PhysicsMaterial2D::set_bounciness_Injected", physmat2d_set_bounce},
        {"UnityEngine.PhysicsMaterial2D::get_friction", physmat2d_get_friction},
        {"UnityEngine.PhysicsMaterial2D::get_friction_Injected", physmat2d_get_friction},
        {"UnityEngine.PhysicsMaterial2D::set_friction", physmat2d_set_friction},
        {"UnityEngine.PhysicsMaterial2D::set_friction_Injected", physmat2d_set_friction},

        // --- Group 3: 2D SpriteAtlas ---
        {"UnityEngine.U2D.SpriteAtlas::get_isVariant", atlas_get_is_variant},
        {"UnityEngine.U2D.SpriteAtlas::get_isVariant_Injected", atlas_get_is_variant},
        {"UnityEngine.U2D.SpriteAtlas::get_tag", atlas_get_tag},
        {"UnityEngine.U2D.SpriteAtlas::get_tag_Injected", atlas_get_tag_injected},
        {"UnityEngine.U2D.SpriteAtlas::get_spriteCount", atlas_get_sprite_count},
        {"UnityEngine.U2D.SpriteAtlas::get_spriteCount_Injected", atlas_get_sprite_count},
        {"UnityEngine.U2D.SpriteAtlas::CanBindTo", atlas_can_bind_to},
        {"UnityEngine.U2D.SpriteAtlas::CanBindTo_Injected", atlas_can_bind_to},
        {"UnityEngine.U2D.SpriteAtlas::GetSprite", atlas_get_sprite},
        {"UnityEngine.U2D.SpriteAtlas::GetSprite_Injected", atlas_get_sprite},
        {"UnityEngine.U2D.SpriteAtlas::GetSpritesScripting", atlas_get_sprites_noop},
        {"UnityEngine.U2D.SpriteAtlas::GetSpritesScripting_Injected", atlas_get_sprites_noop},
        {"UnityEngine.U2D.SpriteAtlas::GetSpritesWithNameScripting", atlas_get_sprites_noop},
        {"UnityEngine.U2D.SpriteAtlas::GetSpritesWithNameScripting_Injected",
         atlas_get_sprites_noop},
        {"UnityEngine.U2D.SpriteAtlasManager::Register", tr_noop},
    };

    for (const auto& e : entries) {
        out.add(e.sig, e.fn);
    }
}

} // namespace proscenia
