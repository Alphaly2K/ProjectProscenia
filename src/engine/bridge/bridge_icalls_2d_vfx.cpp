#include "proscenia/engine/unity_object_bridge.hpp"

#include "bridge_internal.hpp"

#include "proscenia/core/math.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace proscenia {

namespace {

using bridge_detail::extract_native_ptr;
using bridge_detail::ManagedSpanWrapper;
using bridge_detail::tr_noop;

// Public Unity blittable Vector3Int (12 bytes) and BoundsInt (24 bytes) layouts.
struct Vec3i {
    int32_t x = 0;
    int32_t y = 0;
    int32_t z = 0;
};
static_assert(sizeof(Vec3i) == 12u, "Vector3Int must be 12 bytes");
static_assert(sizeof(Vec3) == 12u, "Vector3 must be 12 bytes");
static_assert(sizeof(Color) == 16u, "Color must be 16 bytes");

struct Vec3iHash {
    size_t operator()(const Vec3i& v) const noexcept {
        uint64_t h = static_cast<uint32_t>(v.x);
        h = (h * 0x9E3779B97F4A7C15ULL) ^ static_cast<uint32_t>(v.y);
        h = (h * 0x9E3779B97F4A7C15ULL) ^ static_cast<uint32_t>(v.z);
        return static_cast<size_t>(h ^ (h >> 32u));
    }
};

struct Vec3iEq {
    bool operator()(const Vec3i& a, const Vec3i& b) const noexcept {
        return a.x == b.x && a.y == b.y && a.z == b.z;
    }
};

// Public UnityEngine.ParticleSystem / module default values per Unity scripting docs.
struct ParticleSystemState {
    bool is_playing = false;
    bool is_emitting = false;
    bool is_paused = false;
    float time = 0.0f;
    uint32_t random_seed = 0u;
    bool use_auto_random_seed = true;
    int32_t particle_count = 0;

    // Opaque raw particle storage enabling SetParticles -> GetParticles round-trips
    // without hardcoding a version-specific Particle struct layout.
    std::vector<uint8_t> particle_bytes;
    size_t particle_stride = 0u;

    // MainModule
    float duration = 5.0f;
    bool loop = true;
    bool play_on_awake = true;
    float simulation_speed = 1.0f;
    int32_t max_particles = 1000;
    int32_t stop_action = 0;       // ParticleSystemStopAction.None
    int32_t simulation_space = 0;  // ParticleSystemSimulationSpace.Local
    int32_t scaling_mode = 1;      // ParticleSystemScalingMode.Local
    float start_lifetime_multiplier = 1.0f;
    float start_speed_multiplier = 5.0f;
    float start_size_multiplier = 1.0f;
    float start_rotation_multiplier = 0.0f;
    float gravity_modifier_multiplier = 0.0f;

    // EmissionModule
    bool emission_enabled = true;
    float rate_over_time_multiplier = 10.0f;
    float rate_over_distance_multiplier = 0.0f;
    int32_t burst_count = 0;

    // ShapeModule
    bool shape_enabled = true;
    int32_t shape_type = 4; // ParticleSystemShapeType.Cone
    float shape_radius = 1.0f;
    float shape_angle = 25.0f;
    Vec3 shape_scale{1.0f, 1.0f, 1.0f};

    // Additional modules
    bool color_over_lifetime_enabled = false;
    bool size_over_lifetime_enabled = false;
    bool velocity_over_lifetime_enabled = false;
};

struct ParticleSystemRendererState {
    int32_t render_mode = 0; // ParticleSystemRenderMode.Billboard
    int32_t alignment = 0;   // ParticleSystemRenderSpace.View
    int32_t sort_mode = 0;   // ParticleSystemSortMode.None
};

struct LineRendererState {
    std::vector<Vec3> positions;
    float start_width = 1.0f;
    float end_width = 1.0f;
    float width_multiplier = 1.0f;
    Color start_color{1.0f, 1.0f, 1.0f, 1.0f};
    Color end_color{1.0f, 1.0f, 1.0f, 1.0f};
    bool loop = false;
    bool use_world_space = true;
    int32_t num_corner_vertices = 0;
    int32_t num_cap_vertices = 0;
    int32_t texture_mode = 0; // LineTextureMode.Stretch
    int32_t alignment = 0;    // LineAlignment.View
};

struct TrailRendererState {
    std::vector<Vec3> positions;
    float time = 5.0f;
    float start_width = 1.0f;
    float end_width = 1.0f;
    float width_multiplier = 1.0f;
    Color start_color{1.0f, 1.0f, 1.0f, 1.0f};
    Color end_color{1.0f, 1.0f, 1.0f, 1.0f};
    bool emitting = true;
    bool autodestruct = false;
    float min_vertex_distance = 0.1f;
};

struct GridLayoutState {
    Vec3 cell_size{1.0f, 1.0f, 0.0f};
    Vec3 cell_gap{0.0f, 0.0f, 0.0f};
    int32_t cell_layout = 0;  // GridLayout.CellLayout.Rectangle
    int32_t cell_swizzle = 0; // GridLayout.CellSwizzle.XYZ
};

struct TileCellData {
    NativeAssetObject* tile = nullptr;
    Color color{1.0f, 1.0f, 1.0f, 1.0f};
    int32_t flags = 0;
    bool has_color = false;
    bool has_flags = false;
};

struct TilemapState {
    std::unordered_map<Vec3i, TileCellData, Vec3iHash, Vec3iEq> cells;
    Vec3i origin{0, 0, 0};
    Vec3i size{0, 0, 0};
    Color color{1.0f, 1.0f, 1.0f, 1.0f};
    Vec3 tile_anchor{0.5f, 0.5f, 0.0f};
    int32_t orientation = 0; // Tilemap.Orientation.XY
};

struct Vfx2DBridgeState {
    std::unordered_map<const NativeAssetObject*, ParticleSystemState> particle_systems;
    std::unordered_map<const NativeAssetObject*, ParticleSystemRendererState> particle_renderers;
    std::unordered_map<const NativeAssetObject*, LineRendererState> line_renderers;
    std::unordered_map<const NativeAssetObject*, TrailRendererState> trail_renderers;
    std::unordered_map<const NativeAssetObject*, GridLayoutState> grid_layouts;
    std::unordered_map<const NativeAssetObject*, TilemapState> tilemaps;
};

std::unordered_map<const UnityObjectBridge*, Vfx2DBridgeState>& vfx2d_states() {
    static std::unordered_map<const UnityObjectBridge*, Vfx2DBridgeState> s_map;
    return s_map;
}

Vfx2DBridgeState* find_bridge_state(const UnityObjectBridge* bridge) {
    if (!bridge) return nullptr;
    auto it = vfx2d_states().find(bridge);
    return (it != vfx2d_states().end()) ? &it->second : nullptr;
}

const NativeAssetObject* get_nat(const UnityObjectBridge* self, proscenia_script_host_t* h,
                                 const proscenia_value_t& v) {
    return self ? self->find_native(extract_native_ptr(h, v)) : nullptr;
}

NativeAssetObject* get_nat_mut(UnityObjectBridge* self, proscenia_script_host_t* h,
                               const proscenia_value_t& v) {
    return self ? self->find_native_mut(extract_native_ptr(h, v)) : nullptr;
}

// Unity ParticleSystem+*Module structs store `ParticleSystem m_ParticleSystem` at offset 0.
// Accept direct NativeAssetObject* pointers, pointer-to-module-struct containing a cached
// NativeAssetObject* at offset 0 (validated via find_native_mut without blind deref), or
// managed object handles via extract_native_ptr.
NativeAssetObject* get_ps_module_nat_mut(UnityObjectBridge* self, proscenia_script_host_t* h,
                                         const proscenia_value_t& v) {
    if (!self) return nullptr;
    if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) {
        if (auto* direct = self->find_native_mut(v.as.ptr)) {
            return direct;
        }
        void* inner = nullptr;
        std::memcpy(&inner, v.as.ptr, sizeof(void*));
        if (inner) {
            if (auto* deref = self->find_native_mut(inner)) {
                return deref;
            }
        }
        return nullptr;
    }
    return self->find_native_mut(extract_native_ptr(h, v));
}

bool read_bool_arg(const proscenia_value_t& v, bool& out) noexcept {
    if (v.kind == PROSCENIA_VAL_BOOL) {
        out = (v.as.b != 0);
        return true;
    }
    if (v.kind == PROSCENIA_VAL_I32) {
        out = (v.as.i32 != 0);
        return true;
    }
    if (v.kind == PROSCENIA_VAL_U32) {
        out = (v.as.u32 != 0u);
        return true;
    }
    return false;
}

bool read_i32_arg(const proscenia_value_t& v, int32_t& out) noexcept {
    if (v.kind == PROSCENIA_VAL_I32) {
        out = v.as.i32;
        return true;
    }
    if (v.kind == PROSCENIA_VAL_U32) {
        out = static_cast<int32_t>(v.as.u32);
        return true;
    }
    if (v.kind == PROSCENIA_VAL_BOOL) {
        out = v.as.b != 0 ? 1 : 0;
        return true;
    }
    if (v.kind == PROSCENIA_VAL_I64) {
        out = static_cast<int32_t>(v.as.i64);
        return true;
    }
    return false;
}

bool read_u32_arg(const proscenia_value_t& v, uint32_t& out) noexcept {
    if (v.kind == PROSCENIA_VAL_U32) {
        out = v.as.u32;
        return true;
    }
    if (v.kind == PROSCENIA_VAL_I32) {
        out = static_cast<uint32_t>(v.as.i32);
        return true;
    }
    if (v.kind == PROSCENIA_VAL_U64) {
        out = static_cast<uint32_t>(v.as.u64);
        return true;
    }
    return false;
}

bool read_f32_arg(const proscenia_value_t& v, float& out) noexcept {
    if (v.kind == PROSCENIA_VAL_F32) {
        out = v.as.f32;
        return true;
    }
    if (v.kind == PROSCENIA_VAL_F64) {
        out = static_cast<float>(v.as.f64);
        return true;
    }
    if (v.kind == PROSCENIA_VAL_I32) {
        out = static_cast<float>(v.as.i32);
        return true;
    }
    if (v.kind == PROSCENIA_VAL_U32) {
        out = static_cast<float>(v.as.u32);
        return true;
    }
    return false;
}

bool read_vec3_arg(const proscenia_value_t& v, Vec3& out) noexcept {
    if (v.kind == PROSCENIA_VAL_VEC3) {
        out = Vec3{v.as.v3.x, v.as.v3.y, v.as.v3.z};
        return true;
    }
    if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) {
        std::memcpy(&out, v.as.ptr, sizeof(Vec3));
        return true;
    }
    if (v.kind == PROSCENIA_VAL_VEC2) {
        out = Vec3{v.as.v2.x, v.as.v2.y, 0.0f};
        return true;
    }
    return false;
}

bool read_vec3i_arg(const proscenia_value_t& v, Vec3i& out) noexcept {
    if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) {
        std::memcpy(&out, v.as.ptr, sizeof(Vec3i));
        return true;
    }
    if (v.kind == PROSCENIA_VAL_VEC3) {
        out = Vec3i{static_cast<int32_t>(v.as.v3.x), static_cast<int32_t>(v.as.v3.y),
                    static_cast<int32_t>(v.as.v3.z)};
        return true;
    }
    return false;
}

bool read_color_arg(const proscenia_value_t& v, Color& out) noexcept {
    if (v.kind == PROSCENIA_VAL_VEC4) {
        out = Color{v.as.v4.x, v.as.v4.y, v.as.v4.z, v.as.v4.w};
        return true;
    }
    if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) {
        std::memcpy(&out, v.as.ptr, sizeof(Color));
        return true;
    }
    return false;
}

void write_bool_res(proscenia_value_t* out_res, bool val) noexcept {
    if (!out_res) return;
    out_res->kind = PROSCENIA_VAL_BOOL;
    out_res->as.b = val ? 1 : 0;
}

void write_i32_res(proscenia_value_t* out_res, int32_t val) noexcept {
    if (!out_res) return;
    out_res->kind = PROSCENIA_VAL_I32;
    out_res->as.i32 = val;
}

void write_u32_res(proscenia_value_t* out_res, uint32_t val) noexcept {
    if (!out_res) return;
    out_res->kind = PROSCENIA_VAL_U32;
    out_res->as.u32 = val;
}

void write_f32_res(proscenia_value_t* out_res, float val) noexcept {
    if (!out_res) return;
    out_res->kind = PROSCENIA_VAL_F32;
    out_res->as.f32 = val;
}

void write_vec3_res(uint32_t argc, const proscenia_value_t* argv, uint32_t out_ptr_idx,
                    proscenia_value_t* out_res, const Vec3& val) noexcept {
    if (argc > out_ptr_idx && argv[out_ptr_idx].kind == PROSCENIA_VAL_PTR &&
        argv[out_ptr_idx].as.ptr) {
        std::memcpy(argv[out_ptr_idx].as.ptr, &val, sizeof(Vec3));
        return;
    }
    if (out_res) {
        out_res->kind = PROSCENIA_VAL_VEC3;
        out_res->as.v3 = {val.x, val.y, val.z};
    }
}

void write_vec3i_res(uint32_t argc, const proscenia_value_t* argv, uint32_t out_ptr_idx,
                     proscenia_value_t* out_res, const Vec3i& val) noexcept {
    if (argc > out_ptr_idx && argv[out_ptr_idx].kind == PROSCENIA_VAL_PTR &&
        argv[out_ptr_idx].as.ptr) {
        std::memcpy(argv[out_ptr_idx].as.ptr, &val, sizeof(Vec3i));
        return;
    }
    if (out_res) {
        out_res->kind = PROSCENIA_VAL_VEC3;
        out_res->as.v3 = {static_cast<float>(val.x), static_cast<float>(val.y),
                          static_cast<float>(val.z)};
    }
}

void write_color_res(uint32_t argc, const proscenia_value_t* argv, uint32_t out_ptr_idx,
                     proscenia_value_t* out_res, const Color& val) noexcept {
    if (argc > out_ptr_idx && argv[out_ptr_idx].kind == PROSCENIA_VAL_PTR &&
        argv[out_ptr_idx].as.ptr) {
        std::memcpy(argv[out_ptr_idx].as.ptr, &val, sizeof(Color));
        return;
    }
    if (out_res) {
        out_res->kind = PROSCENIA_VAL_VEC4;
        out_res->as.v4 = {val.r, val.g, val.b, val.a};
    }
}

void write_obj_res(proscenia_script_host_t* h, proscenia_value_t* out_res,
                   const NativeAssetObject* obj) noexcept {
    if (!out_res) return;
    out_res->kind = PROSCENIA_VAL_OBJECT;
    out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
    if (obj && h && h->vtable && h->vtable->resolve_handle &&
        obj->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->resolve_handle(h, obj->gc_handle, &resolved) == PROSCENIA_SCRIPT_OK) {
            out_res->as.obj = resolved;
        }
    }
}

// -----------------------------------------------------------------------------
// GridLayout coordinate math helpers
// -----------------------------------------------------------------------------

Vec3 apply_swizzle(const Vec3& v, int32_t swizzle) noexcept {
    switch (swizzle) {
        case 1: return Vec3{v.x, v.z, v.y}; // XZY
        case 2: return Vec3{v.y, v.x, v.z}; // YXZ
        case 3: return Vec3{v.y, v.z, v.x}; // YZX
        case 4: return Vec3{v.z, v.x, v.y}; // ZXY
        case 5: return Vec3{v.z, v.y, v.x}; // ZYX
        case 0:
        default: return v; // XYZ
    }
}

Vec3 unapply_swizzle(const Vec3& v, int32_t swizzle) noexcept {
    switch (swizzle) {
        case 1: return Vec3{v.x, v.z, v.y}; // XZY (self-inverse)
        case 2: return Vec3{v.y, v.x, v.z}; // YXZ (self-inverse)
        case 3: return Vec3{v.z, v.x, v.y}; // inverse of YZX is ZXY
        case 4: return Vec3{v.y, v.z, v.x}; // inverse of ZXY is YZX
        case 5: return Vec3{v.z, v.y, v.x}; // ZYX (self-inverse)
        case 0:
        default: return v; // XYZ
    }
}

Vec3 grid_cell_to_local_f(const GridLayoutState& g, const Vec3& cell) noexcept {
    const float sx = g.cell_size.x + g.cell_gap.x;
    const float sy = g.cell_size.y + g.cell_gap.y;
    const float sz = g.cell_size.z + g.cell_gap.z;
    Vec3 local{};
    if (g.cell_layout == 2 || g.cell_layout == 3) {
        // Isometric / IsometricZAsY diamond layout.
        local.x = (cell.x - cell.y) * sx * 0.5f;
        local.y = (cell.x + cell.y) * sy * 0.5f +
                  ((g.cell_layout == 3) ? cell.z * sy * 0.5f : 0.0f);
        local.z = (g.cell_layout == 3) ? 0.0f : cell.z * sz;
    } else {
        local.x = cell.x * sx;
        local.y = cell.y * sy;
        local.z = cell.z * sz;
    }
    return apply_swizzle(local, g.cell_swizzle);
}

Vec3 grid_local_to_cell_f(const GridLayoutState& g, const Vec3& local_swizzled) noexcept {
    const Vec3 local = unapply_swizzle(local_swizzled, g.cell_swizzle);
    const float sx = g.cell_size.x + g.cell_gap.x;
    const float sy = g.cell_size.y + g.cell_gap.y;
    const float sz = g.cell_size.z + g.cell_gap.z;
    constexpr float kEps = 1e-6f;
    if (g.cell_layout == 2 || g.cell_layout == 3) {
        const float u = (std::fabs(sx) > kEps) ? (local.x / sx) : 0.0f;
        const float cz = (std::fabs(sz) > kEps) ? (local.z / sz) : 0.0f;
        const float v_base = (std::fabs(sy) > kEps) ? (local.y / sy) : 0.0f;
        const float v = (g.cell_layout == 3) ? (v_base - cz * 0.5f) : v_base;
        return Vec3{v + u, v - u, cz};
    }
    return Vec3{
        (std::fabs(sx) > kEps) ? (local.x / sx) : 0.0f,
        (std::fabs(sy) > kEps) ? (local.y / sy) : 0.0f,
        (std::fabs(sz) > kEps) ? (local.z / sz) : 0.0f,
    };
}

Vec3 rotate_by_quat(const Quat& q, const Vec3& v) noexcept {
    const Vec3 u{q.x, q.y, q.z};
    const float dot_uv = u.x * v.x + u.y * v.y + u.z * v.z;
    const float dot_uu = u.x * u.x + u.y * u.y + u.z * u.z;
    const Vec3 cross{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
    return Vec3{
        2.0f * dot_uv * u.x + (q.w * q.w - dot_uu) * v.x + 2.0f * q.w * cross.x,
        2.0f * dot_uv * u.y + (q.w * q.w - dot_uu) * v.y + 2.0f * q.w * cross.y,
        2.0f * dot_uv * u.z + (q.w * q.w - dot_uu) * v.z + 2.0f * q.w * cross.z,
    };
}

Vec3 transform_local_to_world(const NativeAssetObject* nat, const Vec3& local) noexcept {
    if (!nat || !nat->owner_go || !nat->owner_go->transform) return local;
    Vec3 p = local;
    const NativeAssetObject* tr = nat->owner_go->transform;
    for (int depth = 0; tr && depth < 32; tr = tr->parent, ++depth) {
        const Vec3 scaled{p.x * tr->local_scale.x, p.y * tr->local_scale.y,
                          p.z * tr->local_scale.z};
        const Vec3 rot = rotate_by_quat(tr->local_rotation, scaled);
        p = Vec3{rot.x + tr->local_position.x, rot.y + tr->local_position.y,
                 rot.z + tr->local_position.z};
    }
    return p;
}

Vec3 transform_world_to_local(const NativeAssetObject* nat, const Vec3& world) noexcept {
    if (!nat || !nat->owner_go || !nat->owner_go->transform) return world;
    const NativeAssetObject* chain[32]{};
    int count = 0;
    for (const NativeAssetObject* tr = nat->owner_go->transform; tr && count < 32;
         tr = tr->parent) {
        chain[count++] = tr;
    }
    constexpr float kEps = 1e-6f;
    Vec3 p = world;
    for (int i = count - 1; i >= 0; --i) {
        const NativeAssetObject* tr = chain[i];
        const Vec3 shifted{p.x - tr->local_position.x, p.y - tr->local_position.y,
                           p.z - tr->local_position.z};
        const Quat conj{-tr->local_rotation.x, -tr->local_rotation.y, -tr->local_rotation.z,
                        tr->local_rotation.w};
        const Vec3 unrot = rotate_by_quat(conj, shifted);
        p = Vec3{
            (std::fabs(tr->local_scale.x) > kEps) ? (unrot.x / tr->local_scale.x) : 0.0f,
            (std::fabs(tr->local_scale.y) > kEps) ? (unrot.y / tr->local_scale.y) : 0.0f,
            (std::fabs(tr->local_scale.z) > kEps) ? (unrot.z / tr->local_scale.z) : 0.0f,
        };
    }
    return p;
}

// -----------------------------------------------------------------------------
// LineRenderer polyline simplification (Ramer-Douglas-Peucker)
// -----------------------------------------------------------------------------

float point_to_segment_dist_sq(const Vec3& p, const Vec3& a, const Vec3& b) noexcept {
    const float abx = b.x - a.x;
    const float aby = b.y - a.y;
    const float abz = b.z - a.z;
    const float apx = p.x - a.x;
    const float apy = p.y - a.y;
    const float apz = p.z - a.z;
    const float ab_len_sq = abx * abx + aby * aby + abz * abz;
    float t = 0.0f;
    if (ab_len_sq > 1e-12f) {
        t = std::clamp((apx * abx + apy * aby + apz * abz) / ab_len_sq, 0.0f, 1.0f);
    }
    const float dx = apx - abx * t;
    const float dy = apy - aby * t;
    const float dz = apz - abz * t;
    return dx * dx + dy * dy + dz * dz;
}

void simplify_polyline_rdp(const std::vector<Vec3>& pts, float tolerance,
                           std::vector<Vec3>& out) {
    if (pts.size() <= 2u || tolerance <= 0.0f) {
        out = pts;
        return;
    }
    const float tol_sq = tolerance * tolerance;
    std::vector<uint8_t> keep(pts.size(), 0u);
    keep.front() = 1u;
    keep.back() = 1u;
    std::vector<std::pair<size_t, size_t>> stack;
    stack.emplace_back(0u, pts.size() - 1u);
    while (!stack.empty()) {
        const auto [lo, hi] = stack.back();
        stack.pop_back();
        if (hi <= lo + 1u) continue;
        float max_d2 = -1.0f;
        size_t split = lo;
        for (size_t i = lo + 1u; i < hi; ++i) {
            const float d2 = point_to_segment_dist_sq(pts[i], pts[lo], pts[hi]);
            if (d2 > max_d2) {
                max_d2 = d2;
                split = i;
            }
        }
        if (max_d2 > tol_sq && split > lo && split < hi) {
            keep[split] = 1u;
            stack.emplace_back(lo, split);
            stack.emplace_back(split, hi);
        }
    }
    out.clear();
    out.reserve(pts.size());
    for (size_t i = 0u; i < pts.size(); ++i) {
        if (keep[i] != 0u) out.push_back(pts[i]);
    }
}

void recompute_tilemap_bounds(const UnityObjectBridge* self, TilemapState& tm) {
    bool found = false;
    Vec3i mn{};
    Vec3i mx{};
    for (const auto& [pos, cell] : tm.cells) {
        if (!cell.tile || (self && !self->is_object_alive(cell.tile))) continue;
        if (!found) {
            mn = pos;
            mx = pos;
            found = true;
        } else {
            mn.x = std::min(mn.x, pos.x);
            mn.y = std::min(mn.y, pos.y);
            mn.z = std::min(mn.z, pos.z);
            mx.x = std::max(mx.x, pos.x);
            mx.y = std::max(mx.y, pos.y);
            mx.z = std::max(mx.z, pos.z);
        }
    }
    if (!found) {
        tm.origin = Vec3i{0, 0, 0};
        tm.size = Vec3i{0, 0, 0};
    } else {
        tm.origin = mn;
        tm.size = Vec3i{mx.x - mn.x + 1, mx.y - mn.y + 1, mx.z - mn.z + 1};
    }
}

void expand_tilemap_bounds(TilemapState& tm, const Vec3i& pos) noexcept {
    if (tm.size.x <= 0 || tm.size.y <= 0 || tm.size.z <= 0) {
        tm.origin = pos;
        tm.size = Vec3i{1, 1, 1};
        return;
    }
    const int32_t min_x = std::min(tm.origin.x, pos.x);
    const int32_t min_y = std::min(tm.origin.y, pos.y);
    const int32_t min_z = std::min(tm.origin.z, pos.z);
    const int32_t max_x = std::max(tm.origin.x + tm.size.x - 1, pos.x);
    const int32_t max_y = std::max(tm.origin.y + tm.size.y - 1, pos.y);
    const int32_t max_z = std::max(tm.origin.z + tm.size.z - 1, pos.z);
    tm.origin = Vec3i{min_x, min_y, min_z};
    tm.size = Vec3i{max_x - min_x + 1, max_y - min_y + 1, max_z - min_z + 1};
}

} // namespace

namespace bridge_detail {

void clear_2d_vfx_state(const UnityObjectBridge* bridge) {
    if (!bridge) return;
    vfx2d_states().erase(bridge);
}

void erase_2d_vfx_object(const UnityObjectBridge* bridge, const NativeAssetObject* nat) {
    if (!bridge || !nat) return;
    auto* st = find_bridge_state(bridge);
    if (!st) return;
    st->particle_systems.erase(nat);
    st->particle_renderers.erase(nat);
    st->line_renderers.erase(nat);
    st->trail_renderers.erase(nat);
    st->grid_layouts.erase(nat);
    st->tilemaps.erase(nat);
    for (auto& [tm_nat, tm] : st->tilemaps) {
        (void)tm_nat;
        for (auto& [pos, cell] : tm.cells) {
            (void)pos;
            if (cell.tile == nat) {
                cell.tile = nullptr;
            }
        }
    }
}

} // namespace bridge_detail

void UnityObjectBridge::append_icalls_2d_vfx(IcallBindingList& out) {
    // -------------------------------------------------------------------------
    // 1. ParticleSystem playback & state
    // -------------------------------------------------------------------------
    auto ps_play = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                      const proscenia_value_t* argv, proscenia_value_t*,
                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                auto& ps = vfx2d_states()[self].particle_systems[nat];
                ps.is_playing = true;
                ps.is_emitting = true;
                ps.is_paused = false;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_stop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                      const proscenia_value_t* argv, proscenia_value_t*,
                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                auto& ps = vfx2d_states()[self].particle_systems[nat];
                ps.is_playing = false;
                ps.is_emitting = false;
                ps.is_paused = false;
                ps.time = 0.0f;
                int32_t stop_behavior = 0; // ParticleSystemStopBehavior.StopEmittingAndClear
                if (argc >= 3) {
                    (void)read_i32_arg(argv[2], stop_behavior);
                }
                if (stop_behavior == 0) {
                    ps.particle_count = 0;
                    ps.particle_bytes.clear();
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_pause = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                       const proscenia_value_t* argv, proscenia_value_t*,
                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                auto& ps = vfx2d_states()[self].particle_systems[nat];
                ps.is_playing = false;
                ps.is_emitting = false;
                ps.is_paused = true;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_clear = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                       const proscenia_value_t* argv, proscenia_value_t*,
                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                auto& ps = vfx2d_states()[self].particle_systems[nat];
                ps.particle_count = 0;
                ps.particle_bytes.clear();
                ps.time = 0.0f;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_emit = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                      const proscenia_value_t* argv, proscenia_value_t*,
                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                auto& ps = vfx2d_states()[self].particle_systems[nat];
                int32_t count = 1;
                if (argc >= 3 && read_i32_arg(argv[2], count)) {
                    // Emit(EmitParams, int count)
                } else if (argc >= 2) {
                    (void)read_i32_arg(argv[1], count);
                }
                if (count > 0) {
                    const int64_t next =
                        static_cast<int64_t>(ps.particle_count) + static_cast<int64_t>(count);
                    const int32_t cap = std::max(0, ps.max_particles);
                    ps.particle_count = static_cast<int32_t>(std::min<int64_t>(next, cap));
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_simulate = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                auto& ps = vfx2d_states()[self].particle_systems[nat];
                float dt = 0.0f;
                if (argc >= 2) (void)read_f32_arg(argv[1], dt);
                bool restart = false;
                if (argc >= 4) (void)read_bool_arg(argv[3], restart);
                if (restart) {
                    ps.time = 0.0f;
                    ps.particle_count = 0;
                    ps.particle_bytes.clear();
                }
                const float step = std::max(0.0f, dt) * ps.simulation_speed;
                ps.time += step;
                if (ps.duration > 1e-6f) {
                    if (ps.loop) {
                        ps.time = std::fmod(ps.time, ps.duration);
                    } else if (ps.time > ps.duration) {
                        ps.time = ps.duration;
                    }
                }
                ps.is_playing = false;
                ps.is_emitting = false;
                ps.is_paused = true;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_is_alive = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool alive = false;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        const auto& ps = it->second;
                        alive = ps.is_playing || ps.is_emitting || ps.particle_count > 0;
                    }
                }
            }
        }
        write_bool_res(out_res, alive);
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_get_is_playing = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = false;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.is_playing;
                    }
                }
            }
        }
        write_bool_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_get_is_emitting = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = false;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.is_emitting;
                    }
                }
            }
        }
        write_bool_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_get_is_paused = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = false;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.is_paused;
                    }
                }
            }
        }
        write_bool_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_get_is_stopped = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = true;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        const auto& ps = it->second;
                        val = !ps.is_playing && !ps.is_paused && !ps.is_emitting;
                    }
                }
            }
        }
        write_bool_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_get_particle_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.particle_count;
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_get_time = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 0.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.time;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_set_time = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 0.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].time = std::max(0.0f, val);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_get_random_seed = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        uint32_t val = 0u;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.random_seed;
                    }
                }
            }
        }
        write_u32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_set_random_seed = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        uint32_t val = 0u;
        if (self && argc >= 2 && read_u32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].random_seed = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_get_auto_seed = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = true;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.use_auto_random_seed;
                    }
                }
            }
        }
        write_bool_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_set_auto_seed = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = true;
        if (self && argc >= 2 && read_bool_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].use_auto_random_seed = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_get_particles = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t written = 0;
        if (self && argc >= 2) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        const auto& ps = it->second;
                        int32_t req_size = ps.particle_count;
                        int32_t offset = 0;
                        if (argc >= 3) {
                            int32_t s = 0;
                            if (read_i32_arg(argv[2], s) && s >= 0) {
                                req_size = std::min(req_size, s);
                            }
                        }
                        if (argc >= 4) {
                            int32_t o = 0;
                            if (read_i32_arg(argv[3], o) && o >= 0) offset = o;
                        }
                        if (argv[1].kind == PROSCENIA_VAL_OBJECT &&
                            argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL && h && h->vtable &&
                            h->vtable->get_array_data) {
                            const void* raw = nullptr;
                            size_t arr_len = 0u;
                            size_t elem_size = 0u;
                            if (h->vtable->get_array_data(h, argv[1].as.obj, &raw, &arr_len,
                                                          &elem_size) == PROSCENIA_SCRIPT_OK &&
                                elem_size > 0u) {
                                const int32_t max_copy =
                                    static_cast<int32_t>(std::min<size_t>(
                                        arr_len, static_cast<size_t>(std::max(0, req_size))));
                                const size_t avail =
                                    (ps.particle_stride == elem_size &&
                                     static_cast<size_t>(offset) * elem_size <=
                                         ps.particle_bytes.size())
                                        ? (ps.particle_bytes.size() / elem_size -
                                           static_cast<size_t>(offset))
                                        : 0u;
                                const size_t to_copy =
                                    std::min<size_t>(static_cast<size_t>(std::max(0, max_copy)),
                                                     avail);
                                if (to_copy > 0u && h->vtable->write_array_data) {
                                    (void)h->vtable->write_array_data(
                                        h, argv[1].as.obj, 0u,
                                        ps.particle_bytes.data() +
                                            static_cast<size_t>(offset) * elem_size,
                                        to_copy * elem_size);
                                }
                                written = max_copy;
                            }
                        } else {
                            written = std::max(0, req_size);
                        }
                    }
                }
            }
        }
        write_i32_res(out_res, written);
        return PROSCENIA_SCRIPT_OK;
    };

    auto ps_set_particles = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2) return PROSCENIA_SCRIPT_OK;
        auto* nat = get_nat_mut(self, h, argv[0]);
        if (!nat) return PROSCENIA_SCRIPT_OK;
        auto& ps = vfx2d_states()[self].particle_systems[nat];
        const int32_t cap = std::max(0, ps.max_particles);
        int32_t req_size = -1;
        int32_t offset = 0;
        if (argc >= 3) (void)read_i32_arg(argv[2], req_size);
        if (argc >= 4) (void)read_i32_arg(argv[3], offset);
        if (offset < 0) offset = 0;

        if (argv[1].kind == PROSCENIA_VAL_OBJECT && argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL &&
            h && h->vtable && h->vtable->get_array_data) {
            const void* raw = nullptr;
            size_t arr_len = 0u;
            size_t elem_size = 0u;
            if (h->vtable->get_array_data(h, argv[1].as.obj, &raw, &arr_len, &elem_size) ==
                    PROSCENIA_SCRIPT_OK &&
                raw && elem_size > 0u) {
                const size_t off_sz = static_cast<size_t>(offset);
                if (off_sz >= arr_len) {
                    ps.particle_count = 0;
                    ps.particle_bytes.clear();
                    return PROSCENIA_SCRIPT_OK;
                }
                size_t count = arr_len - off_sz;
                if (req_size >= 0) {
                    count = std::min(count, static_cast<size_t>(req_size));
                }
                count = std::min(count, static_cast<size_t>(cap));
                constexpr size_t kMaxBytes = 16u * 1024u * 1024u;
                if (count > kMaxBytes / elem_size) {
                    count = kMaxBytes / elem_size;
                }
                const auto* src = static_cast<const uint8_t*>(raw) + off_sz * elem_size;
                ps.particle_stride = elem_size;
                ps.particle_bytes.assign(src, src + count * elem_size);
                ps.particle_count = static_cast<int32_t>(count);
            }
        } else if (req_size >= 0) {
            ps.particle_count = std::min(req_size, cap);
            ps.particle_bytes.clear();
            ps.particle_stride = 0u;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    // -------------------------------------------------------------------------
    // ParticleSystem+MainModule
    // -------------------------------------------------------------------------
    auto ps_main_get_duration = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 5.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.duration;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_set_duration = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t*,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 5.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].duration = std::max(0.0f, val);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_get_loop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = true;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.loop;
                    }
                }
            }
        }
        write_bool_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_set_loop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = true;
        if (self && argc >= 2 && read_bool_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].loop = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_get_play_on_awake = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = true;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.play_on_awake;
                    }
                }
            }
        }
        write_bool_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_set_play_on_awake = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t*,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = true;
        if (self && argc >= 2 && read_bool_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].play_on_awake = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_get_sim_speed = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.simulation_speed;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_set_sim_speed = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].simulation_speed = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_get_max_particles = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 1000;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.max_particles;
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_set_max_particles = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t*,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 1000;
        if (self && argc >= 2 && read_i32_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                auto& ps = vfx2d_states()[self].particle_systems[nat];
                ps.max_particles = std::max(0, val);
                if (ps.particle_count > ps.max_particles) {
                    ps.particle_count = ps.max_particles;
                    if (ps.particle_stride > 0u) {
                        const size_t keep_bytes =
                            static_cast<size_t>(ps.particle_count) * ps.particle_stride;
                        if (keep_bytes < ps.particle_bytes.size()) {
                            ps.particle_bytes.resize(keep_bytes);
                        }
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_get_stop_action = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.stop_action;
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_set_stop_action = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 2 && read_i32_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].stop_action = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_get_sim_space = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.simulation_space;
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_set_sim_space = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 2 && read_i32_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].simulation_space = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_get_scaling_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 1;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.scaling_mode;
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_set_scaling_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t*,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 1;
        if (self && argc >= 2 && read_i32_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].scaling_mode = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_get_start_lifetime_mul = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                             const proscenia_value_t* argv,
                                             proscenia_value_t* out_res,
                                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.start_lifetime_multiplier;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_set_start_lifetime_mul = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                             const proscenia_value_t* argv, proscenia_value_t*,
                                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].start_lifetime_multiplier = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_get_start_speed_mul = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv,
                                          proscenia_value_t* out_res,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 5.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.start_speed_multiplier;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_set_start_speed_mul = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t*,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 5.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].start_speed_multiplier = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_get_start_size_mul = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                         const proscenia_value_t* argv, proscenia_value_t* out_res,
                                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.start_size_multiplier;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_set_start_size_mul = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                         const proscenia_value_t* argv, proscenia_value_t*,
                                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].start_size_multiplier = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_get_start_rot_mul = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 0.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.start_rotation_multiplier;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_set_start_rot_mul = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t*,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 0.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].start_rotation_multiplier = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_get_gravity_mul = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 0.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.gravity_modifier_multiplier;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_main_set_gravity_mul = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 0.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].gravity_modifier_multiplier = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    // -------------------------------------------------------------------------
    // ParticleSystem+EmissionModule
    // -------------------------------------------------------------------------
    auto ps_em_get_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = true;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.emission_enabled;
                    }
                }
            }
        }
        write_bool_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_em_set_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = true;
        if (self && argc >= 2 && read_bool_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].emission_enabled = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_em_get_rate_time = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 10.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.rate_over_time_multiplier;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_em_set_rate_time = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 10.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].rate_over_time_multiplier = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_em_get_rate_dist = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 0.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.rate_over_distance_multiplier;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_em_set_rate_dist = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 0.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].rate_over_distance_multiplier = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_em_get_burst_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.burst_count;
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_em_set_burst_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 2 && read_i32_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].burst_count = std::max(0, val);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    // -------------------------------------------------------------------------
    // ParticleSystem+ShapeModule
    // -------------------------------------------------------------------------
    auto ps_sh_get_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = true;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.shape_enabled;
                    }
                }
            }
        }
        write_bool_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_sh_set_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = true;
        if (self && argc >= 2 && read_bool_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].shape_enabled = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_sh_get_shape_type = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 4;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.shape_type;
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_sh_set_shape_type = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t*,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 4;
        if (self && argc >= 2 && read_i32_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].shape_type = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_sh_get_radius = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.shape_radius;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_sh_set_radius = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].shape_radius = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_sh_get_angle = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 25.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.shape_angle;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_sh_set_angle = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 25.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].shape_angle = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_sh_get_scale = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3 val = Vec3::one();
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.shape_scale;
                    }
                }
            }
        }
        write_vec3_res(argc, argv, 1u, out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_sh_set_scale = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3 val = Vec3::one();
        if (self && argc >= 2 && read_vec3_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].shape_scale = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    // ColorOverLifetime / SizeOverLifetime / VelocityOverLifetime modules
    auto ps_col_get_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = false;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.color_over_lifetime_enabled;
                    }
                }
            }
        }
        write_bool_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_col_set_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = false;
        if (self && argc >= 2 && read_bool_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].color_over_lifetime_enabled = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_sol_get_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = false;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.size_over_lifetime_enabled;
                    }
                }
            }
        }
        write_bool_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_sol_set_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = false;
        if (self && argc >= 2 && read_bool_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].size_over_lifetime_enabled = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_vol_get_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = false;
        if (self && argc >= 1) {
            if (const auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_systems.find(nat);
                        it != st->particle_systems.end()) {
                        val = it->second.velocity_over_lifetime_enabled;
                    }
                }
            }
        }
        write_bool_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ps_vol_set_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = false;
        if (self && argc >= 2 && read_bool_arg(argv[1], val)) {
            if (auto* nat = get_ps_module_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_systems[nat].velocity_over_lifetime_enabled = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    // ParticleSystemRenderer
    auto psr_get_render_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_renderers.find(nat);
                        it != st->particle_renderers.end()) {
                        val = it->second.render_mode;
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto psr_set_render_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 2 && read_i32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_renderers[nat].render_mode = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto psr_get_alignment = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_renderers.find(nat);
                        it != st->particle_renderers.end()) {
                        val = it->second.alignment;
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto psr_set_alignment = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 2 && read_i32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_renderers[nat].alignment = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto psr_get_sort_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->particle_renderers.find(nat);
                        it != st->particle_renderers.end()) {
                        val = it->second.sort_mode;
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto psr_set_sort_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 2 && read_i32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].particle_renderers[nat].sort_mode = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    // -------------------------------------------------------------------------
    // 2. LineRenderer
    // -------------------------------------------------------------------------
    auto lr_get_pos_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->line_renderers.find(nat);
                        it != st->line_renderers.end()) {
                        val = static_cast<int32_t>(it->second.positions.size());
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_set_pos_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t count = 0;
        if (self && argc >= 2 && read_i32_arg(argv[1], count)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                constexpr int32_t kMaxPoints = 1048576;
                const size_t clamped =
                    static_cast<size_t>(std::clamp(count, 0, kMaxPoints));
                vfx2d_states()[self].line_renderers[nat].positions.resize(clamped, Vec3::zero());
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_set_pos = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t idx = -1;
        Vec3 pos = Vec3::zero();
        if (self && argc >= 3 && read_i32_arg(argv[1], idx) && read_vec3_arg(argv[2], pos)) {
            if (idx >= 0) {
                if (auto* nat = get_nat_mut(self, h, argv[0])) {
                    auto& lr = vfx2d_states()[self].line_renderers[nat];
                    const size_t i = static_cast<size_t>(idx);
                    if (i < lr.positions.size()) {
                        lr.positions[i] = pos;
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_get_pos = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t* out_res,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3 pos = Vec3::zero();
        int32_t idx = -1;
        if (self && argc >= 2 && read_i32_arg(argv[1], idx) && idx >= 0) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->line_renderers.find(nat);
                        it != st->line_renderers.end()) {
                        const size_t i = static_cast<size_t>(idx);
                        if (i < it->second.positions.size()) {
                            pos = it->second.positions[i];
                        }
                    }
                }
            }
        }
        write_vec3_res(argc, argv, 2u, out_res, pos);
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_set_positions = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2) return PROSCENIA_SCRIPT_OK;
        auto* nat = get_nat_mut(self, h, argv[0]);
        if (!nat) return PROSCENIA_SCRIPT_OK;
        auto& lr = vfx2d_states()[self].line_renderers[nat];
        constexpr size_t kMaxPoints = 1048576u;
        if (argv[1].kind == PROSCENIA_VAL_OBJECT && argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL &&
            h && h->vtable && h->vtable->get_array_data) {
            const void* raw = nullptr;
            size_t len = 0u;
            size_t esz = 0u;
            if (h->vtable->get_array_data(h, argv[1].as.obj, &raw, &len, &esz) ==
                    PROSCENIA_SCRIPT_OK &&
                raw && esz == sizeof(Vec3)) {
                const size_t count = std::min(len, kMaxPoints);
                lr.positions.resize(count);
                if (count > 0u) {
                    std::memcpy(lr.positions.data(), raw, count * sizeof(Vec3));
                }
            }
        } else if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* span = static_cast<const ManagedSpanWrapper*>(argv[1].as.ptr);
            if (span->begin && span->length > 0) {
                const size_t count = std::min<size_t>(static_cast<size_t>(span->length), kMaxPoints);
                lr.positions.resize(count);
                std::memcpy(lr.positions.data(), span->begin, count * sizeof(Vec3));
            } else {
                lr.positions.clear();
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_get_positions = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t copied = 0;
        if (self && argc >= 2) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->line_renderers.find(nat);
                        it != st->line_renderers.end()) {
                        const auto& pts = it->second.positions;
                        if (argv[1].kind == PROSCENIA_VAL_OBJECT &&
                            argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL && h && h->vtable &&
                            h->vtable->get_array_data && h->vtable->write_array_data) {
                            const void* raw = nullptr;
                            size_t len = 0u;
                            size_t esz = 0u;
                            if (h->vtable->get_array_data(h, argv[1].as.obj, &raw, &len, &esz) ==
                                    PROSCENIA_SCRIPT_OK &&
                                esz == sizeof(Vec3)) {
                                const size_t n = std::min(len, pts.size());
                                if (n > 0u) {
                                    (void)h->vtable->write_array_data(
                                        h, argv[1].as.obj, 0u, pts.data(), n * sizeof(Vec3));
                                }
                                copied = static_cast<int32_t>(n);
                            }
                        } else if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                            auto* span = static_cast<ManagedSpanWrapper*>(argv[1].as.ptr);
                            if (span->begin && span->length > 0) {
                                const size_t n = std::min(
                                    static_cast<size_t>(span->length), pts.size());
                                if (n > 0u) {
                                    std::memcpy(const_cast<void*>(span->begin), pts.data(),
                                                n * sizeof(Vec3));
                                }
                                copied = static_cast<int32_t>(n);
                            }
                        }
                    }
                }
            }
        }
        write_i32_res(out_res, copied);
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_get_start_width = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->line_renderers.find(nat);
                        it != st->line_renderers.end()) {
                        val = it->second.start_width;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_set_start_width = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].line_renderers[nat].start_width = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_get_end_width = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->line_renderers.find(nat);
                        it != st->line_renderers.end()) {
                        val = it->second.end_width;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_set_end_width = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].line_renderers[nat].end_width = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_get_width_mul = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->line_renderers.find(nat);
                        it != st->line_renderers.end()) {
                        val = it->second.width_multiplier;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_set_width_mul = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].line_renderers[nat].width_multiplier = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_get_start_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Color val{1.0f, 1.0f, 1.0f, 1.0f};
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->line_renderers.find(nat);
                        it != st->line_renderers.end()) {
                        val = it->second.start_color;
                    }
                }
            }
        }
        write_color_res(argc, argv, 1u, out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_set_start_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Color val{};
        if (self && argc >= 2 && read_color_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].line_renderers[nat].start_color = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_get_end_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Color val{1.0f, 1.0f, 1.0f, 1.0f};
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->line_renderers.find(nat);
                        it != st->line_renderers.end()) {
                        val = it->second.end_color;
                    }
                }
            }
        }
        write_color_res(argc, argv, 1u, out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_set_end_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Color val{};
        if (self && argc >= 2 && read_color_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].line_renderers[nat].end_color = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_get_loop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = false;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->line_renderers.find(nat);
                        it != st->line_renderers.end()) {
                        val = it->second.loop;
                    }
                }
            }
        }
        write_bool_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_set_loop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = false;
        if (self && argc >= 2 && read_bool_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].line_renderers[nat].loop = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_get_use_world_space = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = true;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->line_renderers.find(nat);
                        it != st->line_renderers.end()) {
                        val = it->second.use_world_space;
                    }
                }
            }
        }
        write_bool_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_set_use_world_space = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = true;
        if (self && argc >= 2 && read_bool_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].line_renderers[nat].use_world_space = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_get_corner_verts = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->line_renderers.find(nat);
                        it != st->line_renderers.end()) {
                        val = it->second.num_corner_vertices;
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_set_corner_verts = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 2 && read_i32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].line_renderers[nat].num_corner_vertices = std::max(0, val);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_get_cap_verts = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->line_renderers.find(nat);
                        it != st->line_renderers.end()) {
                        val = it->second.num_cap_vertices;
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_set_cap_verts = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 2 && read_i32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].line_renderers[nat].num_cap_vertices = std::max(0, val);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_get_tex_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->line_renderers.find(nat);
                        it != st->line_renderers.end()) {
                        val = it->second.texture_mode;
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_set_tex_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 2 && read_i32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].line_renderers[nat].texture_mode = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_get_alignment = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->line_renderers.find(nat);
                        it != st->line_renderers.end()) {
                        val = it->second.alignment;
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_set_alignment = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 2 && read_i32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].line_renderers[nat].alignment = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto lr_simplify = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float tol = 0.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], tol) && tol > 0.0f) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                auto& lr = vfx2d_states()[self].line_renderers[nat];
                if (lr.positions.size() > 2u) {
                    std::vector<Vec3> simplified;
                    simplify_polyline_rdp(lr.positions, tol, simplified);
                    lr.positions = std::move(simplified);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    // -------------------------------------------------------------------------
    // TrailRenderer
    // -------------------------------------------------------------------------
    auto tr_get_time = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 5.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->trail_renderers.find(nat);
                        it != st->trail_renderers.end()) {
                        val = it->second.time;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_time = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 5.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].trail_renderers[nat].time = std::max(0.0f, val);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_start_width = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->trail_renderers.find(nat);
                        it != st->trail_renderers.end()) {
                        val = it->second.start_width;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_start_width = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].trail_renderers[nat].start_width = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_end_width = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->trail_renderers.find(nat);
                        it != st->trail_renderers.end()) {
                        val = it->second.end_width;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_end_width = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].trail_renderers[nat].end_width = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_width_mul = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->trail_renderers.find(nat);
                        it != st->trail_renderers.end()) {
                        val = it->second.width_multiplier;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_width_mul = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 1.0f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].trail_renderers[nat].width_multiplier = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_start_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Color val{1.0f, 1.0f, 1.0f, 1.0f};
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->trail_renderers.find(nat);
                        it != st->trail_renderers.end()) {
                        val = it->second.start_color;
                    }
                }
            }
        }
        write_color_res(argc, argv, 1u, out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_start_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Color val{};
        if (self && argc >= 2 && read_color_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].trail_renderers[nat].start_color = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_end_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Color val{1.0f, 1.0f, 1.0f, 1.0f};
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->trail_renderers.find(nat);
                        it != st->trail_renderers.end()) {
                        val = it->second.end_color;
                    }
                }
            }
        }
        write_color_res(argc, argv, 1u, out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_end_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Color val{};
        if (self && argc >= 2 && read_color_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].trail_renderers[nat].end_color = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_emitting = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = true;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->trail_renderers.find(nat);
                        it != st->trail_renderers.end()) {
                        val = it->second.emitting;
                    }
                }
            }
        }
        write_bool_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_emitting = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = true;
        if (self && argc >= 2 && read_bool_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].trail_renderers[nat].emitting = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_autodestruct = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = false;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->trail_renderers.find(nat);
                        it != st->trail_renderers.end()) {
                        val = it->second.autodestruct;
                    }
                }
            }
        }
        write_bool_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_autodestruct = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = false;
        if (self && argc >= 2 && read_bool_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].trail_renderers[nat].autodestruct = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_min_vtx_dist = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 0.1f;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->trail_renderers.find(nat);
                        it != st->trail_renderers.end()) {
                        val = it->second.min_vertex_distance;
                    }
                }
            }
        }
        write_f32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_min_vtx_dist = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = 0.1f;
        if (self && argc >= 2 && read_f32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].trail_renderers[nat].min_vertex_distance = std::max(0.0f, val);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_pos_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->trail_renderers.find(nat);
                        it != st->trail_renderers.end()) {
                        val = static_cast<int32_t>(it->second.positions.size());
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_clear = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                       const proscenia_value_t* argv, proscenia_value_t*,
                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].trail_renderers[nat].positions.clear();
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_add_pos = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3 pos = Vec3::zero();
        if (self && argc >= 2 && read_vec3_arg(argv[1], pos)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                auto& tr = vfx2d_states()[self].trail_renderers[nat];
                bool accept = tr.positions.empty() || tr.min_vertex_distance <= 0.0f;
                if (!accept) {
                    const Vec3& last = tr.positions.back();
                    const float dx = pos.x - last.x;
                    const float dy = pos.y - last.y;
                    const float dz = pos.z - last.z;
                    accept = (dx * dx + dy * dy + dz * dz) >=
                             (tr.min_vertex_distance * tr.min_vertex_distance);
                }
                if (accept) {
                    constexpr size_t kMaxTrailPoints = 1048576u;
                    if (tr.positions.size() < kMaxTrailPoints) {
                        tr.positions.push_back(pos);
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_pos = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t* out_res,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3 pos = Vec3::zero();
        int32_t idx = -1;
        if (self && argc >= 2 && read_i32_arg(argv[1], idx) && idx >= 0) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->trail_renderers.find(nat);
                        it != st->trail_renderers.end()) {
                        const size_t i = static_cast<size_t>(idx);
                        if (i < it->second.positions.size()) {
                            pos = it->second.positions[i];
                        }
                    }
                }
            }
        }
        write_vec3_res(argc, argv, 2u, out_res, pos);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_pos = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t idx = -1;
        Vec3 pos = Vec3::zero();
        if (self && argc >= 3 && read_i32_arg(argv[1], idx) && read_vec3_arg(argv[2], pos)) {
            if (idx >= 0) {
                if (auto* nat = get_nat_mut(self, h, argv[0])) {
                    auto& tr = vfx2d_states()[self].trail_renderers[nat];
                    const size_t i = static_cast<size_t>(idx);
                    if (i < tr.positions.size()) {
                        tr.positions[i] = pos;
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    // -------------------------------------------------------------------------
    // 3. GridLayout & Grid
    // -------------------------------------------------------------------------
    auto gl_get_cell_size = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3 val{1.0f, 1.0f, 0.0f};
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->grid_layouts.find(nat); it != st->grid_layouts.end()) {
                        val = it->second.cell_size;
                    }
                }
            }
        }
        write_vec3_res(argc, argv, 1u, out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_set_cell_size = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3 val{1.0f, 1.0f, 0.0f};
        if (self && argc >= 2 && read_vec3_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].grid_layouts[nat].cell_size = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_get_cell_gap = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3 val = Vec3::zero();
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->grid_layouts.find(nat); it != st->grid_layouts.end()) {
                        val = it->second.cell_gap;
                    }
                }
            }
        }
        write_vec3_res(argc, argv, 1u, out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_set_cell_gap = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3 val = Vec3::zero();
        if (self && argc >= 2 && read_vec3_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].grid_layouts[nat].cell_gap = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_get_cell_layout = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->grid_layouts.find(nat); it != st->grid_layouts.end()) {
                        val = it->second.cell_layout;
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_set_cell_layout = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 2 && read_i32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].grid_layouts[nat].cell_layout = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_get_cell_swizzle = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->grid_layouts.find(nat); it != st->grid_layouts.end()) {
                        val = it->second.cell_swizzle;
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_set_cell_swizzle = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 2 && read_i32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].grid_layouts[nat].cell_swizzle = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_cell_to_local = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        GridLayoutState g{};
        Vec3i cell{};
        if (self && argc >= 2) {
            (void)read_vec3i_arg(argv[1], cell);
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->grid_layouts.find(nat); it != st->grid_layouts.end()) {
                        g = it->second;
                    }
                }
            }
        }
        const Vec3 local = grid_cell_to_local_f(
            g, Vec3{static_cast<float>(cell.x), static_cast<float>(cell.y),
                    static_cast<float>(cell.z)});
        write_vec3_res(argc, argv, 2u, out_res, local);
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_local_to_cell = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        GridLayoutState g{};
        Vec3 local{};
        if (self && argc >= 2) {
            (void)read_vec3_arg(argv[1], local);
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->grid_layouts.find(nat); it != st->grid_layouts.end()) {
                        g = it->second;
                    }
                }
            }
        }
        const Vec3 cf = grid_local_to_cell_f(g, local);
        const Vec3i cell{static_cast<int32_t>(std::floor(cf.x)),
                         static_cast<int32_t>(std::floor(cf.y)),
                         static_cast<int32_t>(std::floor(cf.z))};
        write_vec3i_res(argc, argv, 2u, out_res, cell);
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_cell_to_world = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        GridLayoutState g{};
        Vec3i cell{};
        const NativeAssetObject* nat = nullptr;
        if (self && argc >= 2) {
            (void)read_vec3i_arg(argv[1], cell);
            nat = get_nat(self, h, argv[0]);
            if (nat) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->grid_layouts.find(nat); it != st->grid_layouts.end()) {
                        g = it->second;
                    }
                }
            }
        }
        const Vec3 local = grid_cell_to_local_f(
            g, Vec3{static_cast<float>(cell.x), static_cast<float>(cell.y),
                    static_cast<float>(cell.z)});
        const Vec3 world = transform_local_to_world(nat, local);
        write_vec3_res(argc, argv, 2u, out_res, world);
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_world_to_cell = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        GridLayoutState g{};
        Vec3 world{};
        const NativeAssetObject* nat = nullptr;
        if (self && argc >= 2) {
            (void)read_vec3_arg(argv[1], world);
            nat = get_nat(self, h, argv[0]);
            if (nat) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->grid_layouts.find(nat); it != st->grid_layouts.end()) {
                        g = it->second;
                    }
                }
            }
        }
        const Vec3 local = transform_world_to_local(nat, world);
        const Vec3 cf = grid_local_to_cell_f(g, local);
        const Vec3i cell{static_cast<int32_t>(std::floor(cf.x)),
                         static_cast<int32_t>(std::floor(cf.y)),
                         static_cast<int32_t>(std::floor(cf.z))};
        write_vec3i_res(argc, argv, 2u, out_res, cell);
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_cell_to_local_interp = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        GridLayoutState g{};
        Vec3 cell{};
        if (self && argc >= 2) {
            (void)read_vec3_arg(argv[1], cell);
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->grid_layouts.find(nat); it != st->grid_layouts.end()) {
                        g = it->second;
                    }
                }
            }
        }
        write_vec3_res(argc, argv, 2u, out_res, grid_cell_to_local_f(g, cell));
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_local_to_cell_interp = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        GridLayoutState g{};
        Vec3 local{};
        if (self && argc >= 2) {
            (void)read_vec3_arg(argv[1], local);
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->grid_layouts.find(nat); it != st->grid_layouts.end()) {
                        g = it->second;
                    }
                }
            }
        }
        write_vec3_res(argc, argv, 2u, out_res, grid_local_to_cell_f(g, local));
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_get_layout_cell_center = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        GridLayoutState g{};
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->grid_layouts.find(nat); it != st->grid_layouts.end()) {
                        g = it->second;
                    }
                }
            }
        }
        const Vec3 center = apply_swizzle(
            Vec3{g.cell_size.x * 0.5f, g.cell_size.y * 0.5f, g.cell_size.z * 0.5f},
            g.cell_swizzle);
        write_vec3_res(argc, argv, 1u, out_res, center);
        return PROSCENIA_SCRIPT_OK;
    };

    // -------------------------------------------------------------------------
    // Tilemap
    // -------------------------------------------------------------------------
    auto tm_get_tile_asset = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const NativeAssetObject* tile = nullptr;
        Vec3i pos{};
        if (self && argc >= 2 && read_vec3i_arg(argv[1], pos)) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->tilemaps.find(nat); it != st->tilemaps.end()) {
                        if (auto cit = it->second.cells.find(pos); cit != it->second.cells.end()) {
                            if (cit->second.tile && self->is_object_alive(cit->second.tile)) {
                                tile = cit->second.tile;
                            }
                        }
                    }
                }
            }
        }
        write_obj_res(h, out_res, tile);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_set_tile_asset = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3i pos{};
        if (!self || argc < 3 || !read_vec3i_arg(argv[1], pos)) return PROSCENIA_SCRIPT_OK;
        auto* nat = get_nat_mut(self, h, argv[0]);
        if (!nat) return PROSCENIA_SCRIPT_OK;
        auto& tm = vfx2d_states()[self].tilemaps[nat];
        auto* tile = get_nat_mut(self, h, argv[2]);
        if (!tile) {
            auto cit = tm.cells.find(pos);
            if (cit != tm.cells.end()) {
                cit->second.tile = nullptr;
                if (!cit->second.has_color && !cit->second.has_flags) {
                    tm.cells.erase(cit);
                }
            }
        } else {
            auto& cell = tm.cells[pos];
            cell.tile = tile;
            expand_tilemap_bounds(tm, pos);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_clear_all = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                auto& tm = vfx2d_states()[self].tilemaps[nat];
                tm.cells.clear();
                tm.origin = Vec3i{0, 0, 0};
                tm.size = Vec3i{0, 0, 0};
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_compress_bounds = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                if (auto* st = find_bridge_state(self)) {
                    if (auto it = st->tilemaps.find(nat); it != st->tilemaps.end()) {
                        recompute_tilemap_bounds(self, it->second);
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_resize_bounds = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                auto& tm = vfx2d_states()[self].tilemaps[nat];
                tm.size.x = std::max(0, tm.size.x);
                tm.size.y = std::max(0, tm.size.y);
                tm.size.z = std::max(0, tm.size.z);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_get_origin = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3i val{0, 0, 0};
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->tilemaps.find(nat); it != st->tilemaps.end()) {
                        val = it->second.origin;
                    }
                }
            }
        }
        write_vec3i_res(argc, argv, 1u, out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_set_origin = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3i val{};
        if (self && argc >= 2 && read_vec3i_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].tilemaps[nat].origin = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_get_size = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3i val{0, 0, 0};
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->tilemaps.find(nat); it != st->tilemaps.end()) {
                        val = it->second.size;
                    }
                }
            }
        }
        write_vec3i_res(argc, argv, 1u, out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_set_size = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3i val{};
        if (self && argc >= 2 && read_vec3i_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].tilemaps[nat].size =
                    Vec3i{std::max(0, val.x), std::max(0, val.y), std::max(0, val.z)};
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_get_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Color val{1.0f, 1.0f, 1.0f, 1.0f};
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->tilemaps.find(nat); it != st->tilemaps.end()) {
                        val = it->second.color;
                    }
                }
            }
        }
        write_color_res(argc, argv, 1u, out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_set_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Color val{};
        if (self && argc >= 2 && read_color_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].tilemaps[nat].color = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_get_cell_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Color val{1.0f, 1.0f, 1.0f, 1.0f};
        Vec3i pos{};
        if (self && argc >= 2 && read_vec3i_arg(argv[1], pos)) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->tilemaps.find(nat); it != st->tilemaps.end()) {
                        if (auto cit = it->second.cells.find(pos);
                            cit != it->second.cells.end() && cit->second.has_color) {
                            val = cit->second.color;
                        }
                    }
                }
            }
        }
        write_color_res(argc, argv, 2u, out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_set_cell_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3i pos{};
        Color col{};
        if (self && argc >= 3 && read_vec3i_arg(argv[1], pos) && read_color_arg(argv[2], col)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                auto& cell = vfx2d_states()[self].tilemaps[nat].cells[pos];
                cell.color = col;
                cell.has_color = true;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_get_tile_flags = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0; // TileFlags.None
        Vec3i pos{};
        if (self && argc >= 2 && read_vec3i_arg(argv[1], pos)) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->tilemaps.find(nat); it != st->tilemaps.end()) {
                        if (auto cit = it->second.cells.find(pos);
                            cit != it->second.cells.end() && cit->second.has_flags) {
                            val = cit->second.flags;
                        }
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_set_tile_flags = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3i pos{};
        int32_t flags = 0;
        if (self && argc >= 3 && read_vec3i_arg(argv[1], pos) && read_i32_arg(argv[2], flags)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                auto& cell = vfx2d_states()[self].tilemaps[nat].cells[pos];
                cell.flags = flags;
                cell.has_flags = true;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_get_tile_anchor = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3 val{0.5f, 0.5f, 0.0f};
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->tilemaps.find(nat); it != st->tilemaps.end()) {
                        val = it->second.tile_anchor;
                    }
                }
            }
        }
        write_vec3_res(argc, argv, 1u, out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_set_tile_anchor = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3 val{};
        if (self && argc >= 2 && read_vec3_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].tilemaps[nat].tile_anchor = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_get_orientation = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0; // Tilemap.Orientation.XY
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->tilemaps.find(nat); it != st->tilemaps.end()) {
                        val = it->second.orientation;
                    }
                }
            }
        }
        write_i32_res(out_res, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_set_orientation = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = 0;
        if (self && argc >= 2 && read_i32_arg(argv[1], val)) {
            if (auto* nat = get_nat_mut(self, h, argv[0])) {
                vfx2d_states()[self].tilemaps[nat].orientation = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_get_sprite = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const NativeAssetObject* sprite = nullptr;
        Vec3i pos{};
        if (self && argc >= 2 && read_vec3i_arg(argv[1], pos)) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                if (const auto* st = find_bridge_state(self)) {
                    if (auto it = st->tilemaps.find(nat); it != st->tilemaps.end()) {
                        if (auto cit = it->second.cells.find(pos); cit != it->second.cells.end()) {
                            const NativeAssetObject* tile = cit->second.tile;
                            if (tile && self->is_object_alive(tile)) {
                                if (tile->class_id == 213) {
                                    sprite = tile;
                                } else if (tile->sr_sprite &&
                                           self->is_object_alive(tile->sr_sprite)) {
                                    sprite = tile->sr_sprite;
                                } else if (tile->ui_sprite &&
                                           self->is_object_alive(tile->ui_sprite)) {
                                    sprite = tile->ui_sprite;
                                }
                            }
                        }
                    }
                }
            }
        }
        write_obj_res(h, out_res, sprite);
        return PROSCENIA_SCRIPT_OK;
    };
    auto tm_get_layout_grid = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const NativeAssetObject* grid = nullptr;
        if (self && argc >= 1) {
            if (const auto* nat = get_nat(self, h, argv[0])) {
                const auto* st = find_bridge_state(self);
                const NativeAssetObject* go = nat->owner_go;
                for (int depth = 0; go && depth < 32 && !grid; ++depth) {
                    for (const auto* comp : go->components) {
                        if (!comp || !self->is_object_alive(comp)) continue;
                        const bool is_grid_class = (comp->class_id == 156049354);
                        const bool is_grid_script =
                            (comp->script_full_name == "UnityEngine.Grid" ||
                             comp->script_full_name == "UnityEngine.GridLayout");
                        const bool in_state =
                            (st && st->grid_layouts.find(comp) != st->grid_layouts.end());
                        if (is_grid_class || is_grid_script || in_state) {
                            grid = comp;
                            break;
                        }
                    }
                    go = (go->transform && go->transform->parent)
                             ? go->transform->parent->owner_go
                             : nullptr;
                }
            }
        }
        write_obj_res(h, out_res, grid);
        return PROSCENIA_SCRIPT_OK;
    };

    const IcallBindingList::Entry bindings[] = {
        // ParticleSystem playback & state
        {"UnityEngine.ParticleSystem::Play", ps_play},
        {"UnityEngine.ParticleSystem::Play_Injected", ps_play},
        {"UnityEngine.ParticleSystem::Stop", ps_stop},
        {"UnityEngine.ParticleSystem::Stop_Injected", ps_stop},
        {"UnityEngine.ParticleSystem::Pause", ps_pause},
        {"UnityEngine.ParticleSystem::Pause_Injected", ps_pause},
        {"UnityEngine.ParticleSystem::Clear", ps_clear},
        {"UnityEngine.ParticleSystem::Clear_Injected", ps_clear},
        {"UnityEngine.ParticleSystem::Emit", ps_emit},
        {"UnityEngine.ParticleSystem::Emit_Injected", ps_emit},
        {"UnityEngine.ParticleSystem::Emit_Internal", ps_emit},
        {"UnityEngine.ParticleSystem::Emit_Internal_Injected", ps_emit},
        {"UnityEngine.ParticleSystem::Simulate", ps_simulate},
        {"UnityEngine.ParticleSystem::Simulate_Injected", ps_simulate},
        {"UnityEngine.ParticleSystem::IsAlive", ps_is_alive},
        {"UnityEngine.ParticleSystem::IsAlive_Injected", ps_is_alive},
        {"UnityEngine.ParticleSystem::get_isPlaying", ps_get_is_playing},
        {"UnityEngine.ParticleSystem::get_isPlaying_Injected", ps_get_is_playing},
        {"UnityEngine.ParticleSystem::get_isEmitting", ps_get_is_emitting},
        {"UnityEngine.ParticleSystem::get_isEmitting_Injected", ps_get_is_emitting},
        {"UnityEngine.ParticleSystem::get_isPaused", ps_get_is_paused},
        {"UnityEngine.ParticleSystem::get_isPaused_Injected", ps_get_is_paused},
        {"UnityEngine.ParticleSystem::get_isStopped", ps_get_is_stopped},
        {"UnityEngine.ParticleSystem::get_isStopped_Injected", ps_get_is_stopped},
        {"UnityEngine.ParticleSystem::get_particleCount", ps_get_particle_count},
        {"UnityEngine.ParticleSystem::get_particleCount_Injected", ps_get_particle_count},
        {"UnityEngine.ParticleSystem::get_time", ps_get_time},
        {"UnityEngine.ParticleSystem::get_time_Injected", ps_get_time},
        {"UnityEngine.ParticleSystem::set_time", ps_set_time},
        {"UnityEngine.ParticleSystem::set_time_Injected", ps_set_time},
        {"UnityEngine.ParticleSystem::get_randomSeed", ps_get_random_seed},
        {"UnityEngine.ParticleSystem::get_randomSeed_Injected", ps_get_random_seed},
        {"UnityEngine.ParticleSystem::set_randomSeed", ps_set_random_seed},
        {"UnityEngine.ParticleSystem::set_randomSeed_Injected", ps_set_random_seed},
        {"UnityEngine.ParticleSystem::get_useAutoRandomSeed", ps_get_auto_seed},
        {"UnityEngine.ParticleSystem::get_useAutoRandomSeed_Injected", ps_get_auto_seed},
        {"UnityEngine.ParticleSystem::set_useAutoRandomSeed", ps_set_auto_seed},
        {"UnityEngine.ParticleSystem::set_useAutoRandomSeed_Injected", ps_set_auto_seed},
        {"UnityEngine.ParticleSystem::GetParticles", ps_get_particles},
        {"UnityEngine.ParticleSystem::GetParticles_Injected", ps_get_particles},
        {"UnityEngine.ParticleSystem::SetParticles", ps_set_particles},
        {"UnityEngine.ParticleSystem::SetParticles_Injected", ps_set_particles},

        // ParticleSystem+MainModule
        {"UnityEngine.ParticleSystem+MainModule::get_duration", ps_main_get_duration},
        {"UnityEngine.ParticleSystem+MainModule::get_duration_Injected", ps_main_get_duration},
        {"UnityEngine.ParticleSystem+MainModule::set_duration", ps_main_set_duration},
        {"UnityEngine.ParticleSystem+MainModule::set_duration_Injected", ps_main_set_duration},
        {"UnityEngine.ParticleSystem+MainModule::get_loop", ps_main_get_loop},
        {"UnityEngine.ParticleSystem+MainModule::get_loop_Injected", ps_main_get_loop},
        {"UnityEngine.ParticleSystem+MainModule::set_loop", ps_main_set_loop},
        {"UnityEngine.ParticleSystem+MainModule::set_loop_Injected", ps_main_set_loop},
        {"UnityEngine.ParticleSystem+MainModule::get_playOnAwake", ps_main_get_play_on_awake},
        {"UnityEngine.ParticleSystem+MainModule::get_playOnAwake_Injected",
         ps_main_get_play_on_awake},
        {"UnityEngine.ParticleSystem+MainModule::set_playOnAwake", ps_main_set_play_on_awake},
        {"UnityEngine.ParticleSystem+MainModule::set_playOnAwake_Injected",
         ps_main_set_play_on_awake},
        {"UnityEngine.ParticleSystem+MainModule::get_simulationSpeed", ps_main_get_sim_speed},
        {"UnityEngine.ParticleSystem+MainModule::get_simulationSpeed_Injected",
         ps_main_get_sim_speed},
        {"UnityEngine.ParticleSystem+MainModule::set_simulationSpeed", ps_main_set_sim_speed},
        {"UnityEngine.ParticleSystem+MainModule::set_simulationSpeed_Injected",
         ps_main_set_sim_speed},
        {"UnityEngine.ParticleSystem+MainModule::get_maxParticles", ps_main_get_max_particles},
        {"UnityEngine.ParticleSystem+MainModule::get_maxParticles_Injected",
         ps_main_get_max_particles},
        {"UnityEngine.ParticleSystem+MainModule::set_maxParticles", ps_main_set_max_particles},
        {"UnityEngine.ParticleSystem+MainModule::set_maxParticles_Injected",
         ps_main_set_max_particles},
        {"UnityEngine.ParticleSystem+MainModule::get_stopAction", ps_main_get_stop_action},
        {"UnityEngine.ParticleSystem+MainModule::get_stopAction_Injected",
         ps_main_get_stop_action},
        {"UnityEngine.ParticleSystem+MainModule::set_stopAction", ps_main_set_stop_action},
        {"UnityEngine.ParticleSystem+MainModule::set_stopAction_Injected",
         ps_main_set_stop_action},
        {"UnityEngine.ParticleSystem+MainModule::get_simulationSpace", ps_main_get_sim_space},
        {"UnityEngine.ParticleSystem+MainModule::get_simulationSpace_Injected",
         ps_main_get_sim_space},
        {"UnityEngine.ParticleSystem+MainModule::set_simulationSpace", ps_main_set_sim_space},
        {"UnityEngine.ParticleSystem+MainModule::set_simulationSpace_Injected",
         ps_main_set_sim_space},
        {"UnityEngine.ParticleSystem+MainModule::get_scalingMode", ps_main_get_scaling_mode},
        {"UnityEngine.ParticleSystem+MainModule::get_scalingMode_Injected",
         ps_main_get_scaling_mode},
        {"UnityEngine.ParticleSystem+MainModule::set_scalingMode", ps_main_set_scaling_mode},
        {"UnityEngine.ParticleSystem+MainModule::set_scalingMode_Injected",
         ps_main_set_scaling_mode},
        {"UnityEngine.ParticleSystem+MainModule::get_startLifetimeMultiplier",
         ps_main_get_start_lifetime_mul},
        {"UnityEngine.ParticleSystem+MainModule::get_startLifetimeMultiplier_Injected",
         ps_main_get_start_lifetime_mul},
        {"UnityEngine.ParticleSystem+MainModule::set_startLifetimeMultiplier",
         ps_main_set_start_lifetime_mul},
        {"UnityEngine.ParticleSystem+MainModule::set_startLifetimeMultiplier_Injected",
         ps_main_set_start_lifetime_mul},
        {"UnityEngine.ParticleSystem+MainModule::get_startSpeedMultiplier",
         ps_main_get_start_speed_mul},
        {"UnityEngine.ParticleSystem+MainModule::get_startSpeedMultiplier_Injected",
         ps_main_get_start_speed_mul},
        {"UnityEngine.ParticleSystem+MainModule::set_startSpeedMultiplier",
         ps_main_set_start_speed_mul},
        {"UnityEngine.ParticleSystem+MainModule::set_startSpeedMultiplier_Injected",
         ps_main_set_start_speed_mul},
        {"UnityEngine.ParticleSystem+MainModule::get_startSizeMultiplier",
         ps_main_get_start_size_mul},
        {"UnityEngine.ParticleSystem+MainModule::get_startSizeMultiplier_Injected",
         ps_main_get_start_size_mul},
        {"UnityEngine.ParticleSystem+MainModule::set_startSizeMultiplier",
         ps_main_set_start_size_mul},
        {"UnityEngine.ParticleSystem+MainModule::set_startSizeMultiplier_Injected",
         ps_main_set_start_size_mul},
        {"UnityEngine.ParticleSystem+MainModule::get_startRotationMultiplier",
         ps_main_get_start_rot_mul},
        {"UnityEngine.ParticleSystem+MainModule::get_startRotationMultiplier_Injected",
         ps_main_get_start_rot_mul},
        {"UnityEngine.ParticleSystem+MainModule::set_startRotationMultiplier",
         ps_main_set_start_rot_mul},
        {"UnityEngine.ParticleSystem+MainModule::set_startRotationMultiplier_Injected",
         ps_main_set_start_rot_mul},
        {"UnityEngine.ParticleSystem+MainModule::get_gravityModifierMultiplier",
         ps_main_get_gravity_mul},
        {"UnityEngine.ParticleSystem+MainModule::get_gravityModifierMultiplier_Injected",
         ps_main_get_gravity_mul},
        {"UnityEngine.ParticleSystem+MainModule::set_gravityModifierMultiplier",
         ps_main_set_gravity_mul},
        {"UnityEngine.ParticleSystem+MainModule::set_gravityModifierMultiplier_Injected",
         ps_main_set_gravity_mul},

        // ParticleSystem+EmissionModule
        {"UnityEngine.ParticleSystem+EmissionModule::get_enabled", ps_em_get_enabled},
        {"UnityEngine.ParticleSystem+EmissionModule::get_enabled_Injected", ps_em_get_enabled},
        {"UnityEngine.ParticleSystem+EmissionModule::set_enabled", ps_em_set_enabled},
        {"UnityEngine.ParticleSystem+EmissionModule::set_enabled_Injected", ps_em_set_enabled},
        {"UnityEngine.ParticleSystem+EmissionModule::get_rateOverTimeMultiplier",
         ps_em_get_rate_time},
        {"UnityEngine.ParticleSystem+EmissionModule::get_rateOverTimeMultiplier_Injected",
         ps_em_get_rate_time},
        {"UnityEngine.ParticleSystem+EmissionModule::set_rateOverTimeMultiplier",
         ps_em_set_rate_time},
        {"UnityEngine.ParticleSystem+EmissionModule::set_rateOverTimeMultiplier_Injected",
         ps_em_set_rate_time},
        {"UnityEngine.ParticleSystem+EmissionModule::get_rateOverDistanceMultiplier",
         ps_em_get_rate_dist},
        {"UnityEngine.ParticleSystem+EmissionModule::get_rateOverDistanceMultiplier_Injected",
         ps_em_get_rate_dist},
        {"UnityEngine.ParticleSystem+EmissionModule::set_rateOverDistanceMultiplier",
         ps_em_set_rate_dist},
        {"UnityEngine.ParticleSystem+EmissionModule::set_rateOverDistanceMultiplier_Injected",
         ps_em_set_rate_dist},
        {"UnityEngine.ParticleSystem+EmissionModule::get_burstCount", ps_em_get_burst_count},
        {"UnityEngine.ParticleSystem+EmissionModule::get_burstCount_Injected",
         ps_em_get_burst_count},
        {"UnityEngine.ParticleSystem+EmissionModule::set_burstCount", ps_em_set_burst_count},
        {"UnityEngine.ParticleSystem+EmissionModule::set_burstCount_Injected",
         ps_em_set_burst_count},

        // ParticleSystem+ShapeModule
        {"UnityEngine.ParticleSystem+ShapeModule::get_enabled", ps_sh_get_enabled},
        {"UnityEngine.ParticleSystem+ShapeModule::get_enabled_Injected", ps_sh_get_enabled},
        {"UnityEngine.ParticleSystem+ShapeModule::set_enabled", ps_sh_set_enabled},
        {"UnityEngine.ParticleSystem+ShapeModule::set_enabled_Injected", ps_sh_set_enabled},
        {"UnityEngine.ParticleSystem+ShapeModule::get_shapeType", ps_sh_get_shape_type},
        {"UnityEngine.ParticleSystem+ShapeModule::get_shapeType_Injected", ps_sh_get_shape_type},
        {"UnityEngine.ParticleSystem+ShapeModule::set_shapeType", ps_sh_set_shape_type},
        {"UnityEngine.ParticleSystem+ShapeModule::set_shapeType_Injected", ps_sh_set_shape_type},
        {"UnityEngine.ParticleSystem+ShapeModule::get_radius", ps_sh_get_radius},
        {"UnityEngine.ParticleSystem+ShapeModule::get_radius_Injected", ps_sh_get_radius},
        {"UnityEngine.ParticleSystem+ShapeModule::set_radius", ps_sh_set_radius},
        {"UnityEngine.ParticleSystem+ShapeModule::set_radius_Injected", ps_sh_set_radius},
        {"UnityEngine.ParticleSystem+ShapeModule::get_angle", ps_sh_get_angle},
        {"UnityEngine.ParticleSystem+ShapeModule::get_angle_Injected", ps_sh_get_angle},
        {"UnityEngine.ParticleSystem+ShapeModule::set_angle", ps_sh_set_angle},
        {"UnityEngine.ParticleSystem+ShapeModule::set_angle_Injected", ps_sh_set_angle},
        {"UnityEngine.ParticleSystem+ShapeModule::get_scale", ps_sh_get_scale},
        {"UnityEngine.ParticleSystem+ShapeModule::get_scale_Injected", ps_sh_get_scale},
        {"UnityEngine.ParticleSystem+ShapeModule::set_scale", ps_sh_set_scale},
        {"UnityEngine.ParticleSystem+ShapeModule::set_scale_Injected", ps_sh_set_scale},

        // ParticleSystem+ColorOverLifetimeModule
        {"UnityEngine.ParticleSystem+ColorOverLifetimeModule::get_enabled", ps_col_get_enabled},
        {"UnityEngine.ParticleSystem+ColorOverLifetimeModule::get_enabled_Injected",
         ps_col_get_enabled},
        {"UnityEngine.ParticleSystem+ColorOverLifetimeModule::set_enabled", ps_col_set_enabled},
        {"UnityEngine.ParticleSystem+ColorOverLifetimeModule::set_enabled_Injected",
         ps_col_set_enabled},

        // ParticleSystem+SizeOverLifetimeModule
        {"UnityEngine.ParticleSystem+SizeOverLifetimeModule::get_enabled", ps_sol_get_enabled},
        {"UnityEngine.ParticleSystem+SizeOverLifetimeModule::get_enabled_Injected",
         ps_sol_get_enabled},
        {"UnityEngine.ParticleSystem+SizeOverLifetimeModule::set_enabled", ps_sol_set_enabled},
        {"UnityEngine.ParticleSystem+SizeOverLifetimeModule::set_enabled_Injected",
         ps_sol_set_enabled},

        // ParticleSystem+VelocityOverLifetimeModule
        {"UnityEngine.ParticleSystem+VelocityOverLifetimeModule::get_enabled", ps_vol_get_enabled},
        {"UnityEngine.ParticleSystem+VelocityOverLifetimeModule::get_enabled_Injected",
         ps_vol_get_enabled},
        {"UnityEngine.ParticleSystem+VelocityOverLifetimeModule::set_enabled", ps_vol_set_enabled},
        {"UnityEngine.ParticleSystem+VelocityOverLifetimeModule::set_enabled_Injected",
         ps_vol_set_enabled},

        // ParticleSystemRenderer
        {"UnityEngine.ParticleSystemRenderer::get_renderMode", psr_get_render_mode},
        {"UnityEngine.ParticleSystemRenderer::get_renderMode_Injected", psr_get_render_mode},
        {"UnityEngine.ParticleSystemRenderer::set_renderMode", psr_set_render_mode},
        {"UnityEngine.ParticleSystemRenderer::set_renderMode_Injected", psr_set_render_mode},
        {"UnityEngine.ParticleSystemRenderer::get_alignment", psr_get_alignment},
        {"UnityEngine.ParticleSystemRenderer::get_alignment_Injected", psr_get_alignment},
        {"UnityEngine.ParticleSystemRenderer::set_alignment", psr_set_alignment},
        {"UnityEngine.ParticleSystemRenderer::set_alignment_Injected", psr_set_alignment},
        {"UnityEngine.ParticleSystemRenderer::get_sortMode", psr_get_sort_mode},
        {"UnityEngine.ParticleSystemRenderer::get_sortMode_Injected", psr_get_sort_mode},
        {"UnityEngine.ParticleSystemRenderer::set_sortMode", psr_set_sort_mode},
        {"UnityEngine.ParticleSystemRenderer::set_sortMode_Injected", psr_set_sort_mode},

        // LineRenderer
        {"UnityEngine.LineRenderer::get_positionCount", lr_get_pos_count},
        {"UnityEngine.LineRenderer::get_positionCount_Injected", lr_get_pos_count},
        {"UnityEngine.LineRenderer::set_positionCount", lr_set_pos_count},
        {"UnityEngine.LineRenderer::set_positionCount_Injected", lr_set_pos_count},
        {"UnityEngine.LineRenderer::SetPosition", lr_set_pos},
        {"UnityEngine.LineRenderer::SetPosition_Injected", lr_set_pos},
        {"UnityEngine.LineRenderer::GetPosition", lr_get_pos},
        {"UnityEngine.LineRenderer::GetPosition_Injected", lr_get_pos},
        {"UnityEngine.LineRenderer::SetPositions", lr_set_positions},
        {"UnityEngine.LineRenderer::SetPositions_Injected", lr_set_positions},
        {"UnityEngine.LineRenderer::GetPositions", lr_get_positions},
        {"UnityEngine.LineRenderer::GetPositions_Injected", lr_get_positions},
        {"UnityEngine.LineRenderer::get_startWidth", lr_get_start_width},
        {"UnityEngine.LineRenderer::get_startWidth_Injected", lr_get_start_width},
        {"UnityEngine.LineRenderer::set_startWidth", lr_set_start_width},
        {"UnityEngine.LineRenderer::set_startWidth_Injected", lr_set_start_width},
        {"UnityEngine.LineRenderer::get_endWidth", lr_get_end_width},
        {"UnityEngine.LineRenderer::get_endWidth_Injected", lr_get_end_width},
        {"UnityEngine.LineRenderer::set_endWidth", lr_set_end_width},
        {"UnityEngine.LineRenderer::set_endWidth_Injected", lr_set_end_width},
        {"UnityEngine.LineRenderer::get_widthMultiplier", lr_get_width_mul},
        {"UnityEngine.LineRenderer::get_widthMultiplier_Injected", lr_get_width_mul},
        {"UnityEngine.LineRenderer::set_widthMultiplier", lr_set_width_mul},
        {"UnityEngine.LineRenderer::set_widthMultiplier_Injected", lr_set_width_mul},
        {"UnityEngine.LineRenderer::get_startColor", lr_get_start_color},
        {"UnityEngine.LineRenderer::get_startColor_Injected", lr_get_start_color},
        {"UnityEngine.LineRenderer::set_startColor", lr_set_start_color},
        {"UnityEngine.LineRenderer::set_startColor_Injected", lr_set_start_color},
        {"UnityEngine.LineRenderer::get_endColor", lr_get_end_color},
        {"UnityEngine.LineRenderer::get_endColor_Injected", lr_get_end_color},
        {"UnityEngine.LineRenderer::set_endColor", lr_set_end_color},
        {"UnityEngine.LineRenderer::set_endColor_Injected", lr_set_end_color},
        {"UnityEngine.LineRenderer::get_loop", lr_get_loop},
        {"UnityEngine.LineRenderer::get_loop_Injected", lr_get_loop},
        {"UnityEngine.LineRenderer::set_loop", lr_set_loop},
        {"UnityEngine.LineRenderer::set_loop_Injected", lr_set_loop},
        {"UnityEngine.LineRenderer::get_useWorldSpace", lr_get_use_world_space},
        {"UnityEngine.LineRenderer::get_useWorldSpace_Injected", lr_get_use_world_space},
        {"UnityEngine.LineRenderer::set_useWorldSpace", lr_set_use_world_space},
        {"UnityEngine.LineRenderer::set_useWorldSpace_Injected", lr_set_use_world_space},
        {"UnityEngine.LineRenderer::get_numCornerVertices", lr_get_corner_verts},
        {"UnityEngine.LineRenderer::get_numCornerVertices_Injected", lr_get_corner_verts},
        {"UnityEngine.LineRenderer::set_numCornerVertices", lr_set_corner_verts},
        {"UnityEngine.LineRenderer::set_numCornerVertices_Injected", lr_set_corner_verts},
        {"UnityEngine.LineRenderer::get_numCapVertices", lr_get_cap_verts},
        {"UnityEngine.LineRenderer::get_numCapVertices_Injected", lr_get_cap_verts},
        {"UnityEngine.LineRenderer::set_numCapVertices", lr_set_cap_verts},
        {"UnityEngine.LineRenderer::set_numCapVertices_Injected", lr_set_cap_verts},
        {"UnityEngine.LineRenderer::get_textureMode", lr_get_tex_mode},
        {"UnityEngine.LineRenderer::get_textureMode_Injected", lr_get_tex_mode},
        {"UnityEngine.LineRenderer::set_textureMode", lr_set_tex_mode},
        {"UnityEngine.LineRenderer::set_textureMode_Injected", lr_set_tex_mode},
        {"UnityEngine.LineRenderer::get_alignment", lr_get_alignment},
        {"UnityEngine.LineRenderer::get_alignment_Injected", lr_get_alignment},
        {"UnityEngine.LineRenderer::set_alignment", lr_set_alignment},
        {"UnityEngine.LineRenderer::set_alignment_Injected", lr_set_alignment},
        {"UnityEngine.LineRenderer::Simplify", lr_simplify},
        {"UnityEngine.LineRenderer::Simplify_Injected", lr_simplify},

        // TrailRenderer
        {"UnityEngine.TrailRenderer::get_time", tr_get_time},
        {"UnityEngine.TrailRenderer::get_time_Injected", tr_get_time},
        {"UnityEngine.TrailRenderer::set_time", tr_set_time},
        {"UnityEngine.TrailRenderer::set_time_Injected", tr_set_time},
        {"UnityEngine.TrailRenderer::get_startWidth", tr_get_start_width},
        {"UnityEngine.TrailRenderer::get_startWidth_Injected", tr_get_start_width},
        {"UnityEngine.TrailRenderer::set_startWidth", tr_set_start_width},
        {"UnityEngine.TrailRenderer::set_startWidth_Injected", tr_set_start_width},
        {"UnityEngine.TrailRenderer::get_endWidth", tr_get_end_width},
        {"UnityEngine.TrailRenderer::get_endWidth_Injected", tr_get_end_width},
        {"UnityEngine.TrailRenderer::set_endWidth", tr_set_end_width},
        {"UnityEngine.TrailRenderer::set_endWidth_Injected", tr_set_end_width},
        {"UnityEngine.TrailRenderer::get_widthMultiplier", tr_get_width_mul},
        {"UnityEngine.TrailRenderer::get_widthMultiplier_Injected", tr_get_width_mul},
        {"UnityEngine.TrailRenderer::set_widthMultiplier", tr_set_width_mul},
        {"UnityEngine.TrailRenderer::set_widthMultiplier_Injected", tr_set_width_mul},
        {"UnityEngine.TrailRenderer::get_startColor", tr_get_start_color},
        {"UnityEngine.TrailRenderer::get_startColor_Injected", tr_get_start_color},
        {"UnityEngine.TrailRenderer::set_startColor", tr_set_start_color},
        {"UnityEngine.TrailRenderer::set_startColor_Injected", tr_set_start_color},
        {"UnityEngine.TrailRenderer::get_endColor", tr_get_end_color},
        {"UnityEngine.TrailRenderer::get_endColor_Injected", tr_get_end_color},
        {"UnityEngine.TrailRenderer::set_endColor", tr_set_end_color},
        {"UnityEngine.TrailRenderer::set_endColor_Injected", tr_set_end_color},
        {"UnityEngine.TrailRenderer::get_emitting", tr_get_emitting},
        {"UnityEngine.TrailRenderer::get_emitting_Injected", tr_get_emitting},
        {"UnityEngine.TrailRenderer::set_emitting", tr_set_emitting},
        {"UnityEngine.TrailRenderer::set_emitting_Injected", tr_set_emitting},
        {"UnityEngine.TrailRenderer::get_autodestruct", tr_get_autodestruct},
        {"UnityEngine.TrailRenderer::get_autodestruct_Injected", tr_get_autodestruct},
        {"UnityEngine.TrailRenderer::set_autodestruct", tr_set_autodestruct},
        {"UnityEngine.TrailRenderer::set_autodestruct_Injected", tr_set_autodestruct},
        {"UnityEngine.TrailRenderer::get_minVertexDistance", tr_get_min_vtx_dist},
        {"UnityEngine.TrailRenderer::get_minVertexDistance_Injected", tr_get_min_vtx_dist},
        {"UnityEngine.TrailRenderer::set_minVertexDistance", tr_set_min_vtx_dist},
        {"UnityEngine.TrailRenderer::set_minVertexDistance_Injected", tr_set_min_vtx_dist},
        {"UnityEngine.TrailRenderer::get_positionCount", tr_get_pos_count},
        {"UnityEngine.TrailRenderer::get_positionCount_Injected", tr_get_pos_count},
        {"UnityEngine.TrailRenderer::Clear", tr_clear},
        {"UnityEngine.TrailRenderer::Clear_Injected", tr_clear},
        {"UnityEngine.TrailRenderer::AddPosition", tr_add_pos},
        {"UnityEngine.TrailRenderer::AddPosition_Injected", tr_add_pos},
        {"UnityEngine.TrailRenderer::GetPosition", tr_get_pos},
        {"UnityEngine.TrailRenderer::GetPosition_Injected", tr_get_pos},
        {"UnityEngine.TrailRenderer::SetPosition", tr_set_pos},
        {"UnityEngine.TrailRenderer::SetPosition_Injected", tr_set_pos},

        // GridLayout
        {"UnityEngine.GridLayout::get_cellSize", gl_get_cell_size},
        {"UnityEngine.GridLayout::get_cellSize_Injected", gl_get_cell_size},
        {"UnityEngine.GridLayout::set_cellSize", gl_set_cell_size},
        {"UnityEngine.GridLayout::set_cellSize_Injected", gl_set_cell_size},
        {"UnityEngine.GridLayout::get_cellGap", gl_get_cell_gap},
        {"UnityEngine.GridLayout::get_cellGap_Injected", gl_get_cell_gap},
        {"UnityEngine.GridLayout::set_cellGap", gl_set_cell_gap},
        {"UnityEngine.GridLayout::set_cellGap_Injected", gl_set_cell_gap},
        {"UnityEngine.GridLayout::get_cellLayout", gl_get_cell_layout},
        {"UnityEngine.GridLayout::get_cellLayout_Injected", gl_get_cell_layout},
        {"UnityEngine.GridLayout::set_cellLayout", gl_set_cell_layout},
        {"UnityEngine.GridLayout::set_cellLayout_Injected", gl_set_cell_layout},
        {"UnityEngine.GridLayout::get_cellSwizzle", gl_get_cell_swizzle},
        {"UnityEngine.GridLayout::get_cellSwizzle_Injected", gl_get_cell_swizzle},
        {"UnityEngine.GridLayout::set_cellSwizzle", gl_set_cell_swizzle},
        {"UnityEngine.GridLayout::set_cellSwizzle_Injected", gl_set_cell_swizzle},
        {"UnityEngine.GridLayout::CellToLocal", gl_cell_to_local},
        {"UnityEngine.GridLayout::CellToLocal_Injected", gl_cell_to_local},
        {"UnityEngine.GridLayout::LocalToCell", gl_local_to_cell},
        {"UnityEngine.GridLayout::LocalToCell_Injected", gl_local_to_cell},
        {"UnityEngine.GridLayout::CellToWorld", gl_cell_to_world},
        {"UnityEngine.GridLayout::CellToWorld_Injected", gl_cell_to_world},
        {"UnityEngine.GridLayout::WorldToCell", gl_world_to_cell},
        {"UnityEngine.GridLayout::WorldToCell_Injected", gl_world_to_cell},
        {"UnityEngine.GridLayout::CellToLocalInterpolated", gl_cell_to_local_interp},
        {"UnityEngine.GridLayout::CellToLocalInterpolated_Injected", gl_cell_to_local_interp},
        {"UnityEngine.GridLayout::LocalToCellInterpolated", gl_local_to_cell_interp},
        {"UnityEngine.GridLayout::LocalToCellInterpolated_Injected", gl_local_to_cell_interp},
        {"UnityEngine.GridLayout::GetLayoutCellCenter", gl_get_layout_cell_center},
        {"UnityEngine.GridLayout::GetLayoutCellCenter_Injected", gl_get_layout_cell_center},

        // Grid (shares GridLayout state map)
        {"UnityEngine.Grid::get_cellSize", gl_get_cell_size},
        {"UnityEngine.Grid::get_cellSize_Injected", gl_get_cell_size},
        {"UnityEngine.Grid::set_cellSize", gl_set_cell_size},
        {"UnityEngine.Grid::set_cellSize_Injected", gl_set_cell_size},
        {"UnityEngine.Grid::get_cellGap", gl_get_cell_gap},
        {"UnityEngine.Grid::get_cellGap_Injected", gl_get_cell_gap},
        {"UnityEngine.Grid::set_cellGap", gl_set_cell_gap},
        {"UnityEngine.Grid::set_cellGap_Injected", gl_set_cell_gap},

        // Tilemap
        {"UnityEngine.Tilemaps.Tilemap::GetTileAsset", tm_get_tile_asset},
        {"UnityEngine.Tilemaps.Tilemap::GetTileAsset_Injected", tm_get_tile_asset},
        {"UnityEngine.Tilemaps.Tilemap::SetTileAsset", tm_set_tile_asset},
        {"UnityEngine.Tilemaps.Tilemap::SetTileAsset_Injected", tm_set_tile_asset},
        {"UnityEngine.Tilemaps.Tilemap::RefreshTile", tr_noop},
        {"UnityEngine.Tilemaps.Tilemap::RefreshTile_Injected", tr_noop},
        {"UnityEngine.Tilemaps.Tilemap::RefreshAllTiles", tr_noop},
        {"UnityEngine.Tilemaps.Tilemap::RefreshAllTiles_Injected", tr_noop},
        {"UnityEngine.Tilemaps.Tilemap::ClearAllTiles", tm_clear_all},
        {"UnityEngine.Tilemaps.Tilemap::ClearAllTiles_Injected", tm_clear_all},
        {"UnityEngine.Tilemaps.Tilemap::CompressBounds", tm_compress_bounds},
        {"UnityEngine.Tilemaps.Tilemap::CompressBounds_Injected", tm_compress_bounds},
        {"UnityEngine.Tilemaps.Tilemap::ResizeBounds", tm_resize_bounds},
        {"UnityEngine.Tilemaps.Tilemap::ResizeBounds_Injected", tm_resize_bounds},
        {"UnityEngine.Tilemaps.Tilemap::get_origin", tm_get_origin},
        {"UnityEngine.Tilemaps.Tilemap::get_origin_Injected", tm_get_origin},
        {"UnityEngine.Tilemaps.Tilemap::set_origin", tm_set_origin},
        {"UnityEngine.Tilemaps.Tilemap::set_origin_Injected", tm_set_origin},
        {"UnityEngine.Tilemaps.Tilemap::get_size", tm_get_size},
        {"UnityEngine.Tilemaps.Tilemap::get_size_Injected", tm_get_size},
        {"UnityEngine.Tilemaps.Tilemap::set_size", tm_set_size},
        {"UnityEngine.Tilemaps.Tilemap::set_size_Injected", tm_set_size},
        {"UnityEngine.Tilemaps.Tilemap::get_color", tm_get_color},
        {"UnityEngine.Tilemaps.Tilemap::get_color_Injected", tm_get_color},
        {"UnityEngine.Tilemaps.Tilemap::set_color", tm_set_color},
        {"UnityEngine.Tilemaps.Tilemap::set_color_Injected", tm_set_color},
        {"UnityEngine.Tilemaps.Tilemap::GetColor", tm_get_cell_color},
        {"UnityEngine.Tilemaps.Tilemap::GetColor_Injected", tm_get_cell_color},
        {"UnityEngine.Tilemaps.Tilemap::SetColor", tm_set_cell_color},
        {"UnityEngine.Tilemaps.Tilemap::SetColor_Injected", tm_set_cell_color},
        {"UnityEngine.Tilemaps.Tilemap::GetTileFlags", tm_get_tile_flags},
        {"UnityEngine.Tilemaps.Tilemap::GetTileFlags_Injected", tm_get_tile_flags},
        {"UnityEngine.Tilemaps.Tilemap::SetTileFlags", tm_set_tile_flags},
        {"UnityEngine.Tilemaps.Tilemap::SetTileFlags_Injected", tm_set_tile_flags},
        {"UnityEngine.Tilemaps.Tilemap::get_tileAnchor", tm_get_tile_anchor},
        {"UnityEngine.Tilemaps.Tilemap::get_tileAnchor_Injected", tm_get_tile_anchor},
        {"UnityEngine.Tilemaps.Tilemap::set_tileAnchor", tm_set_tile_anchor},
        {"UnityEngine.Tilemaps.Tilemap::set_tileAnchor_Injected", tm_set_tile_anchor},
        {"UnityEngine.Tilemaps.Tilemap::get_orientation", tm_get_orientation},
        {"UnityEngine.Tilemaps.Tilemap::get_orientation_Injected", tm_get_orientation},
        {"UnityEngine.Tilemaps.Tilemap::set_orientation", tm_set_orientation},
        {"UnityEngine.Tilemaps.Tilemap::set_orientation_Injected", tm_set_orientation},
        {"UnityEngine.Tilemaps.Tilemap::GetSprite", tm_get_sprite},
        {"UnityEngine.Tilemaps.Tilemap::GetSprite_Injected", tm_get_sprite},
        {"UnityEngine.Tilemaps.Tilemap::get_layoutGrid", tm_get_layout_grid},
        {"UnityEngine.Tilemaps.Tilemap::get_layoutGrid_Injected", tm_get_layout_grid},
    };
    for (const auto& b : bindings) {
        out.add(b.sig, b.fn);
    }
}

} // namespace proscenia
