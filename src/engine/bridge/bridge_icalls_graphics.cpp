#include "proscenia/engine/unity_object_bridge.hpp"

#include "bridge_internal.hpp"

#include "proscenia/assets/asset_bundle.hpp"
#include "proscenia/assets/binary_reader.hpp"
#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/core/log.hpp"
#include "proscenia/engine/ui_scene_utils.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>

namespace proscenia {

namespace bridge_detail {

namespace {

struct GlMat4 {
    float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
};

GlMat4 gl_identity() noexcept {
    return GlMat4{};
}

GlMat4 gl_mul(const GlMat4& a, const GlMat4& b) noexcept {
    GlMat4 r{};
    for (int c = 0; c < 4; ++c) {
        for (int row = 0; row < 4; ++row) {
            r.m[c * 4 + row] = a.m[0 * 4 + row] * b.m[c * 4 + 0] +
                               a.m[1 * 4 + row] * b.m[c * 4 + 1] +
                               a.m[2 * 4 + row] * b.m[c * 4 + 2] +
                               a.m[3 * 4 + row] * b.m[c * 4 + 3];
        }
    }
    return r;
}

GlMat4 gl_ortho(float l, float r, float b, float t, float n, float f) noexcept {
    GlMat4 o{};
    const float rl = (std::fabs(r - l) > 1e-6f) ? (r - l) : 1.0f;
    const float tb = (std::fabs(t - b) > 1e-6f) ? (t - b) : 1.0f;
    const float fn = (std::fabs(f - n) > 1e-6f) ? (f - n) : 1.0f;
    o.m[0] = 2.0f / rl;
    o.m[5] = 2.0f / tb;
    o.m[10] = -2.0f / fn;
    o.m[12] = -(r + l) / rl;
    o.m[13] = -(t + b) / tb;
    o.m[14] = -(f + n) / fn;
    o.m[15] = 1.0f;
    return o;
}

GlMat4 gl_from_pos_rot(const Vec3& p, const Quat& q) noexcept {
    const float x = q.x, y = q.y, z = q.z, w = q.w;
    const float xx = x * x, yy = y * y, zz = z * z;
    const float xy = x * y, xz = x * z, yz = y * z;
    const float wx = w * x, wy = w * y, wz = w * z;
    GlMat4 m{};
    m.m[0] = 1.0f - 2.0f * (yy + zz);
    m.m[1] = 2.0f * (xy + wz);
    m.m[2] = 2.0f * (xz - wy);
    m.m[3] = 0.0f;
    m.m[4] = 2.0f * (xy - wz);
    m.m[5] = 1.0f - 2.0f * (xx + zz);
    m.m[6] = 2.0f * (yz + wx);
    m.m[7] = 0.0f;
    m.m[8] = 2.0f * (xz + wy);
    m.m[9] = 2.0f * (yz - wx);
    m.m[10] = 1.0f - 2.0f * (xx + yy);
    m.m[11] = 0.0f;
    m.m[12] = p.x;
    m.m[13] = p.y;
    m.m[14] = p.z;
    m.m[15] = 1.0f;
    return m;
}

struct ImmediateGfxBridgeState {
    std::vector<ImmediateMeshDraw> pending_draws;
    std::vector<ImmediateMeshDraw> last_draws;
    float font_engine_point_size = 90.0f;
    std::unordered_map<const NativeAssetObject*, std::array<int32_t, 13>> rt_descriptors;
    // Ordered list of RenderTexture render passes recorded this frame so ping-pong
    // blit chains (e.g. Naninovel.FX.Blur: rt0 -> rtA -> rtB -> rtA -> rt0) execute
    // chronologically instead of overwriting earlier passes targeting the same RT.
    std::vector<std::pair<const NativeAssetObject*, RtDrawNowBatch>> rt_ops;
    std::unordered_map<int32_t, float> global_floats;
    const NativeAssetObject* active_material = nullptr;
    GlMat4 proj = gl_identity();
    GlMat4 view = gl_identity();
    std::vector<std::pair<GlMat4, GlMat4>> matrix_stack;
    // Immediate-mode GL.Begin/Vertex/TexCoord/Color/End builder
    int32_t gl_mode = -1;
    Vec2 gl_cur_uv{0.0f, 0.0f};
    Color gl_cur_col{1.0f, 1.0f, 1.0f, 1.0f};
    std::vector<Vec3> gl_pos;
    std::vector<Vec2> gl_uv;
    std::vector<Color> gl_col;
    // Tracks RuntimeTexture2D instance_id -> runtime_tex_gen for textures where managed
    // code called Texture2D.Apply(updateMipmaps, makeNoLongerReadable=true).
    // Per Unity's public Texture2D.Apply documentation, once uploaded to the GPU the CPU
    // pixel buffer is no longer readable and can be released immediately.
    std::unordered_map<int32_t, uint32_t> non_readable_textures;
};

std::unordered_map<const UnityObjectBridge*, ImmediateGfxBridgeState>& imm_gfx_states() {
    static std::unordered_map<const UnityObjectBridge*, ImmediateGfxBridgeState> map;
    return map;
}

void record_draw_mesh_now(UnityObjectBridge* self, const NativeAssetObject* rt,
                          const NativeAssetObject* mesh, const GlMat4& model) {
    if (!self || !mesh || !rt || rt->class_id != 84) return;
    const auto* md = self->get_mesh_data(mesh);
    if (!md || md->positions.empty() || md->indices.size() < 3u) return;
    auto& gs = imm_gfx_states()[self];
    const auto* mat = gs.active_material;
    if (!mat) return;
    const auto* main_tex = self->get_material_texture(mat, "_MainTex");
    const auto* trans_tex = self->get_material_texture(mat, "_TransitionTex");
    const float trans_prog =
        std::clamp(self->get_material_float(mat, "_TransitionProgress").value_or(0.0f), 0.0f, 1.0f);
    if (!main_tex && !trans_tex) return;

    auto tint_opt = self->get_material_color(mat, "_TintColor");
    if (!tint_opt) tint_opt = self->get_material_color(mat, "_Color");
    const Color tint = tint_opt.value_or(Color{1.0f, 1.0f, 1.0f, 1.0f});
    const float opacity = self->get_material_float(mat, "_Opacity").value_or(1.0f);
    const GlMat4 mvp = gl_mul(gl_mul(gs.proj, gs.view), model);

    auto push_now = [&](const NativeAssetObject* tex_ptr, float extra_a) {
        if (!tex_ptr || (tex_ptr->class_id != 28 && tex_ptr->class_id != 84)) return;
        const float eff_op = opacity * extra_a;
        if (tint.a * eff_op <= 0.002f) return;
        RtDrawNowCmd cmd{};
        cmd.main_tex = tex_ptr;
        cmd.mat_name = mat->name_utf8;
        cmd.tint = tint;
        cmd.opacity = eff_op;
        std::memcpy(cmd.mvp, mvp.m, sizeof(cmd.mvp));
        cmd.positions = md->positions;
        cmd.uvs = md->uvs;
        cmd.colors = md->colors;
        cmd.indices = md->indices;

        if (!gs.rt_ops.empty() && gs.rt_ops.back().first == rt) {
            if (gs.rt_ops.back().second.cmds.size() < 512u) {
                gs.rt_ops.back().second.cmds.push_back(std::move(cmd));
            }
        } else if (gs.rt_ops.size() < 256u) {
            RtDrawNowBatch batch{};
            batch.clear = false;
            batch.cmds.push_back(std::move(cmd));
            gs.rt_ops.emplace_back(rt, std::move(batch));
        }
    };

    if (trans_tex && trans_prog >= 0.999f) {
        push_now(trans_tex, 1.0f);
    } else if (trans_tex && trans_prog > 0.001f) {
        push_now(main_tex, 1.0f - trans_prog);
        push_now(trans_tex, trans_prog);
    } else {
        push_now(main_tex, 1.0f);
    }
}

void record_blit_to_rt(UnityObjectBridge* self, const NativeAssetObject* src,
                       const NativeAssetObject* dst, const NativeAssetObject* mat,
                       const Vec2& scale, const Vec2& offset, int32_t pass = -1) {
    if (!self || !dst || dst->class_id != 84) return;
    auto& gs = imm_gfx_states()[self];
    if (gs.rt_ops.size() >= 256u) return;

    RtDrawNowBatch batch{};
    batch.clear = true;
    batch.clear_color = Color{0.0f, 0.0f, 0.0f, 0.0f};

    const NativeAssetObject* main_tex = src;
    const NativeAssetObject* trans_tex = nullptr;
    float trans_prog = 0.0f;
    Color tint{1.0f, 1.0f, 1.0f, 1.0f};
    float opacity = 1.0f;
    float blur_radius_px = 0.0f;
    uint8_t blur_axis = 0u;
    std::string mat_name;
    if (mat) {
        mat_name = mat->name_utf8;
        if (!main_tex) main_tex = self->get_material_texture(mat, "_MainTex");
        trans_tex = self->get_material_texture(mat, "_TransitionTex");
        trans_prog = self->get_material_float(mat, "_TransitionProgress").value_or(0.0f);
        auto tint_opt = self->get_material_color(mat, "_TintColor");
        if (!tint_opt) tint_opt = self->get_material_color(mat, "_Color");
        tint = tint_opt.value_or(Color{1.0f, 1.0f, 1.0f, 1.0f});
        opacity = self->get_material_float(mat, "_Opacity").value_or(1.0f);

        // Separable blur materials (e.g. Naninovel.FX.Blur: pass 0 = 4x downsample,
        // pass 1 = horizontal Gaussian, pass 2 = vertical Gaussian, _Intensity in [0, 1]).
        float blur_inten = self->get_material_float(mat, "_Intensity").value_or(0.0f);
        if (blur_inten <= 0.001f) {
            blur_inten = self->get_material_float(mat, "_BlurSize").value_or(0.0f);
        }
        if (blur_inten <= 0.001f) {
            blur_inten = self->get_material_float(mat, "_Radius").value_or(0.0f);
        }
        if (blur_inten > 0.001f) {
            if (pass == 1) {
                blur_radius_px = blur_inten * 9.0f;
                blur_axis = 0u;
            } else if (pass == 2) {
                blur_radius_px = blur_inten * 9.0f;
                blur_axis = 1u;
            } else if (pass < 0) {
                blur_radius_px = blur_inten * 6.0f;
                blur_axis = 2u;
            }
            // pass == 0 is the downsample blit (hardware bilinear filter averages 2x2 cleanly).
        }
    }

    auto push_quad = [&](const NativeAssetObject* tex_ptr, float extra_a) {
        if (!tex_ptr || (tex_ptr->class_id != 28 && tex_ptr->class_id != 84)) return;
        const float eff_op = opacity * extra_a;
        if (tint.a * eff_op <= 0.002f) return;
        RtDrawNowCmd cmd{};
        cmd.main_tex = tex_ptr;
        cmd.mat_name = mat_name;
        cmd.tint = tint;
        cmd.opacity = eff_op;
        cmd.blur_radius_px = blur_radius_px;
        cmd.blur_axis = blur_axis;
        // Identity MVP: clip-space [-1, 1] x [-1, 1] maps directly to full RT [0..rw] x [0..rh].
        const float u0 = offset.x;
        const float v0 = offset.y;
        const float u1 = offset.x + scale.x;
        const float v1 = offset.y + scale.y;
        cmd.positions = {{-1.0f, -1.0f, 0.0f}, {1.0f, -1.0f, 0.0f},
                         {1.0f, 1.0f, 0.0f}, {-1.0f, 1.0f, 0.0f}};
        cmd.uvs = {{u0, v0}, {u1, v0}, {u1, v1}, {u0, v1}};
        cmd.indices = {0u, 1u, 2u, 0u, 2u, 3u};
        batch.cmds.push_back(std::move(cmd));
    };

    const float prog = std::clamp(trans_prog, 0.0f, 1.0f);
    if (trans_tex && prog >= 0.999f) {
        push_quad(trans_tex, 1.0f);
    } else if (trans_tex && prog > 0.001f) {
        push_quad(main_tex, 1.0f - prog);
        push_quad(trans_tex, prog);
    } else {
        push_quad(main_tex, 1.0f);
    }
    gs.rt_ops.emplace_back(dst, std::move(batch));
}

} // namespace

std::vector<ImmediateMeshDraw> drain_immediate_mesh_draws(const UnityObjectBridge* bridge) {
    std::vector<ImmediateMeshDraw> out;
    auto it = imm_gfx_states().find(bridge);
    if (it != imm_gfx_states().end()) {
        out.swap(it->second.pending_draws);
        if (!out.empty()) {
            it->second.last_draws = out;
        }
    }
    return out;
}

std::vector<ImmediateMeshDraw> get_immediate_mesh_draws_snapshot(const UnityObjectBridge* bridge) {
    auto it = imm_gfx_states().find(bridge);
    if (it == imm_gfx_states().end()) return {};
    if (!it->second.pending_draws.empty()) return it->second.pending_draws;
    return it->second.last_draws;
}

void collect_dirty_rt_draw_batches(
    const UnityObjectBridge* bridge,
    std::vector<std::pair<const NativeAssetObject*, RtDrawNowBatch>>& out) {
    out.clear();
    auto it = imm_gfx_states().find(bridge);
    if (it == imm_gfx_states().end()) return;
    out.swap(it->second.rt_ops);
}

} // namespace bridge_detail

struct DecodedSpriteRdMesh {
    bool attempted = false;
    bool has_mesh = false;
    std::vector<Vec2> vertices;
    std::vector<Vec2> uvs;
    std::vector<uint16_t> triangles;
};

static std::unordered_map<const NativeAssetObject*, DecodedSpriteRdMesh>& sprite_rd_mesh_cache() {
    static std::unordered_map<const NativeAssetObject*, DecodedSpriteRdMesh> cache;
    return cache;
}

namespace bridge_detail {

void erase_rt_descriptor(const UnityObjectBridge* bridge, const NativeAssetObject* nat) {
    if (!nat) return;
    sprite_rd_mesh_cache().erase(nat);
    if (!bridge) return;
    auto it = imm_gfx_states().find(bridge);
    if (it == imm_gfx_states().end()) return;
    it->second.rt_descriptors.erase(nat);
    it->second.non_readable_textures.erase(nat->instance_id);
    if (it->second.active_material == nat) {
        it->second.active_material = nullptr;
    }
}

void mark_runtime_texture_non_readable(const UnityObjectBridge* bridge, int32_t instance_id,
                                       uint32_t tex_gen) {
    if (!bridge || instance_id == 0) return;
    imm_gfx_states()[bridge].non_readable_textures[instance_id] = tex_gen;
}

bool is_runtime_texture_non_readable(const UnityObjectBridge* bridge, int32_t instance_id,
                                     uint32_t tex_gen) {
    if (!bridge || instance_id == 0) return false;
    auto it = imm_gfx_states().find(bridge);
    if (it == imm_gfx_states().end()) return false;
    auto nit = it->second.non_readable_textures.find(instance_id);
    return nit != it->second.non_readable_textures.end() && nit->second == tex_gen;
}

void clear_runtime_texture_non_readable(const UnityObjectBridge* bridge, int32_t instance_id) {
    if (!bridge || instance_id == 0) return;
    auto it = imm_gfx_states().find(bridge);
    if (it == imm_gfx_states().end()) return;
    it->second.non_readable_textures.erase(instance_id);
}

void clear_immediate_gfx_state(const UnityObjectBridge* bridge) {
    if (!bridge) return;
    imm_gfx_states().erase(bridge);
}

} // namespace bridge_detail

static const DecodedSpriteRdMesh* get_sprite_rd_mesh(AssetDatabase* assets,
                                                     const NativeAssetObject* sprite) {
    auto& cache = sprite_rd_mesh_cache();
    if (!assets || !sprite || sprite->class_id != 213) return nullptr;
    auto& entry = cache[sprite];
    if (entry.attempted) return entry.has_mesh ? &entry : nullptr;
    entry.attempted = true;
    if (sprite->file_key.empty() || sprite->path_id == 0) return nullptr;
    auto sf_r = assets->load_file(sprite->file_key);
    if (!sf_r || !sf_r.value()) return nullptr;
    auto obj_r = assets->find_object(*sf_r.value(), sprite->path_id);
    if (!obj_r || obj_r.value().payload.empty()) return nullptr;
    const auto& sf = sf_r.value()->file;
    BinaryReader r(obj_r.value().payload, sf.header.big_endian ? ByteOrder::Big : ByteOrder::Little);

    // Skip Sprite header fields up through m_RD.alphaTexture (matching decode_sprite).
    if (!r.read_aligned_string()) return nullptr; // m_Name
    if (!r.read_bytes(16u + 8u + 16u + 4u + 8u + 4u + 1u)) return nullptr;
    if (!r.align(4u)) return nullptr;
    if (!r.read_bytes(24u)) return nullptr; // m_RenderDataKey
    auto tag_cnt = r.read_u32();
    if (!tag_cnt || tag_cnt.value() > 10000u) return nullptr;
    for (uint32_t i = 0; i < tag_cnt.value(); ++i) {
        if (!r.read_aligned_string()) return nullptr;
    }
    if (!r.read_bytes(12u)) return nullptr; // m_SpriteAtlas PPtr
    if (!r.read_bytes(12u)) return nullptr; // m_RD.texture PPtr
    if (!r.read_bytes(12u)) return nullptr; // m_RD.alphaTexture PPtr

    // m_RD.secondaryTextures (Unity 2019.1+)
    if (sf.unity_version.major > 2019 ||
        (sf.unity_version.major == 2019 && sf.unity_version.minor >= 1)) {
        auto sec_cnt = r.read_u32();
        if (!sec_cnt || sec_cnt.value() > 1024u) return nullptr;
        for (uint32_t i = 0; i < sec_cnt.value(); ++i) {
            if (!r.read_bytes(12u)) return nullptr;
            if (!r.read_aligned_string()) return nullptr;
        }
    }
    // m_RD.m_SubMeshes (48 bytes each in Unity 2017.3+)
    auto sm_cnt = r.read_u32();
    if (!sm_cnt || sm_cnt.value() > 1024u) return nullptr;
    uint32_t sm0_idx_count = 0;
    uint32_t sm0_first_byte = 0;
    for (uint32_t i = 0; i < sm_cnt.value(); ++i) {
        auto fb = r.read_u32();
        auto ic = r.read_u32();
        if (!fb || !ic) return nullptr;
        if (i == 0) {
            sm0_first_byte = fb.value();
            sm0_idx_count = ic.value();
        }
        if (!r.read_bytes(40u)) return nullptr;
    }
    // m_RD.m_IndexBuffer (vector<uint8_t>, aligned to 4)
    auto ib_len = r.read_u32();
    if (!ib_len || ib_len.value() > 16u * 1024u * 1024u) return nullptr;
    auto ib_bytes = r.read_bytes(ib_len.value());
    if (!ib_bytes || !r.align(4u)) return nullptr;

    // m_RD.m_VertexData (Unity 2018.1+: m_VertexCount, m_Channels[], m_DataSize[])
    auto vcount_r = r.read_u32();
    auto ch_cnt_r = r.read_u32();
    if (!vcount_r || !ch_cnt_r || vcount_r.value() == 0u || vcount_r.value() > 262144u ||
        ch_cnt_r.value() > 64u) {
        return nullptr;
    }
    const uint32_t vcount = vcount_r.value();
    struct ChInfo {
        uint8_t stream = 0;
        uint8_t offset = 0;
        uint8_t format = 0;
        uint8_t dim = 0;
    };
    std::vector<ChInfo> channels(ch_cnt_r.value());
    for (uint32_t i = 0; i < ch_cnt_r.value(); ++i) {
        auto cb = r.read_bytes(4u);
        if (!cb) return nullptr;
        channels[i].stream = cb.value()[0];
        channels[i].offset = cb.value()[1];
        channels[i].format = cb.value()[2];
        channels[i].dim = cb.value()[3] & 0x0Fu;
    }
    auto vd_len = r.read_u32();
    if (!vd_len || vd_len.value() > 64u * 1024u * 1024u) return nullptr;
    auto vd_bytes = r.read_bytes(vd_len.value());
    if (!vd_bytes) return nullptr;

    auto fmt_bytes = [](uint8_t fmt) -> uint32_t {
        switch (fmt) {
            case 0: return 4u;
            case 1: return 2u;
            case 2: return 1u;
            case 3: return 1u;
            case 4: return 2u;
            case 5: return 2u;
            case 6: return 1u;
            case 7: return 1u;
            case 8: return 2u;
            case 9: return 2u;
            case 10: return 4u;
            case 11: return 4u;
            default: return 4u;
        }
    };
    uint32_t stream_stride[4]{0, 0, 0, 0};
    for (const auto& ch : channels) {
        if (ch.dim == 0 || ch.stream >= 4u) continue;
        const uint32_t end = static_cast<uint32_t>(ch.offset) + fmt_bytes(ch.format) * ch.dim;
        if (end > stream_stride[ch.stream]) stream_stride[ch.stream] = end;
    }
    uint32_t stream_off[4]{0, 0, 0, 0};
    uint32_t cur_off = 0;
    for (int s = 0; s < 4; ++s) {
        if (stream_stride[s] == 0) continue;
        if (s > 0 && cur_off > 0) {
            const uint32_t aligned16 = (cur_off + 15u) & ~15u;
            if (aligned16 + vcount * stream_stride[s] <= vd_bytes.value().size()) {
                uint32_t rem = 0;
                for (int ns = s; ns < 4; ++ns) rem += vcount * stream_stride[ns];
                stream_off[s] = (cur_off + rem == vd_bytes.value().size()) ? cur_off : aligned16;
            } else {
                stream_off[s] = cur_off;
            }
        } else {
            stream_off[s] = cur_off;
        }
        cur_off = stream_off[s] + vcount * stream_stride[s];
    }

    if (channels.empty() || channels[0].dim < 2 || channels[0].format != 0 ||
        channels[0].stream >= 4u) {
        return nullptr;
    }
    const auto& pos_ch = channels[0];
    const uint32_t pos_stride = stream_stride[pos_ch.stream];
    const uint32_t pos_base = stream_off[pos_ch.stream];
    if (pos_stride == 0 || pos_base + vcount * pos_stride > vd_bytes.value().size()) return nullptr;

    entry.vertices.resize(vcount);
    for (uint32_t v = 0; v < vcount; ++v) {
        const uint8_t* ptr = vd_bytes.value().data() + pos_base + v * pos_stride + pos_ch.offset;
        float x = 0.0f, y = 0.0f;
        std::memcpy(&x, ptr, 4u);
        std::memcpy(&y, ptr + 4u, 4u);
        entry.vertices[v] = Vec2{x, y};
    }

    bool got_uv = false;
    if (channels.size() > 4u && channels[4].dim >= 2 && channels[4].format == 0 &&
        channels[4].stream < 4u) {
        const auto& uv_ch = channels[4];
        const uint32_t uv_stride = stream_stride[uv_ch.stream];
        const uint32_t uv_base = stream_off[uv_ch.stream];
        if (uv_stride > 0 && uv_base + vcount * uv_stride <= vd_bytes.value().size()) {
            entry.uvs.resize(vcount);
            for (uint32_t v = 0; v < vcount; ++v) {
                const uint8_t* ptr =
                    vd_bytes.value().data() + uv_base + v * uv_stride + uv_ch.offset;
                float u = 0.0f, vv = 0.0f;
                std::memcpy(&u, ptr, 4u);
                std::memcpy(&vv, ptr + 4u, 4u);
                entry.uvs[v] = Vec2{u, vv};
            }
            got_uv = true;
        }
    }
    if (!got_uv) {
        const float ppu = (sprite->sprite_pixels_to_units > 1e-4f) ? sprite->sprite_pixels_to_units
                                                                   : 100.0f;
        const float tw = (sprite->sprite_texture && sprite->sprite_texture->rt_width > 0)
                             ? static_cast<float>(sprite->sprite_texture->rt_width)
                             : 1.0f;
        const float th = (sprite->sprite_texture && sprite->sprite_texture->rt_height > 0)
                             ? static_cast<float>(sprite->sprite_texture->rt_height)
                             : 1.0f;
        const float px = sprite->sprite_pivot.x * sprite->sprite_rect.width;
        const float py = sprite->sprite_pivot.y * sprite->sprite_rect.height;
        entry.uvs.resize(vcount);
        for (uint32_t v = 0; v < vcount; ++v) {
            const float u = (sprite->sprite_rect.x + px + entry.vertices[v].x * ppu) / tw;
            const float vv = (sprite->sprite_rect.y + py + entry.vertices[v].y * ppu) / th;
            entry.uvs[v] = Vec2{u, vv};
        }
    }

    const uint32_t total_ib_idx = static_cast<uint32_t>(ib_bytes.value().size() / 2u);
    const uint32_t first_idx = sm0_first_byte / 2u;
    const uint32_t use_cnt =
        (sm0_idx_count > 0 && first_idx + sm0_idx_count <= total_ib_idx) ? sm0_idx_count
                                                                         : total_ib_idx;
    if (use_cnt < 3u) return nullptr;
    entry.triangles.resize(use_cnt);
    std::memcpy(entry.triangles.data(), ib_bytes.value().data() + first_idx * 2u, use_cnt * 2u);
    entry.has_mesh = true;
    return &entry;
}

using namespace bridge_detail;

void UnityObjectBridge::append_icalls_graphics(IcallBindingList& out) {
    static const proscenia_icall_fn graphics_current_rp = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                  const proscenia_value_t*, proscenia_value_t* out_res,
                                  proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !self->assets_ || !h || !h->vtable || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (self->cached_rp_gc_handle_ != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, self->cached_rp_gc_handle_, &resolved) ==
                    PROSCENIA_SCRIPT_OK &&
                resolved != PROSCENIA_VM_HANDLE_NULL) {
                if (out_res) out_res->as.obj = resolved;
                return PROSCENIA_SCRIPT_OK;
            }
        }
        if (self->rp_lookup_attempted_) {
            return PROSCENIA_SCRIPT_OK;
        }
        self->rp_lookup_attempted_ = true;
        // Dynamically locate the active RenderPipelineAsset ScriptableObject (e.g. URP) in
        // globalgamemanagers.assets by matching MonoScript class name — no hardcoded path IDs.
        auto ggm_r = self->assets_->load_file("globalgamemanagers.assets");
        if (!ggm_r) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* ggm = ggm_r.value();
        for (const auto& obj : ggm->file.objects) {
            if (obj.class_id != 114) continue;
            auto pl_r = ggm->file.object_payload(ggm->raw_bytes, obj);
            if (!pl_r) continue;
            auto mb_r = decode_mono_behaviour_header(pl_r.value(), ggm->file.header.big_endian);
            if (!mb_r || mb_r.value().script.path_id == 0) continue;
            auto ms_ref = self->assets_->resolve_pptr(*ggm, mb_r.value().script);
            if (!ms_ref || ms_ref.value().object->class_id != 115) continue;
            auto ms_pl = ms_ref.value().file->file.object_payload(ms_ref.value().file->raw_bytes,
                                                                 *ms_ref.value().object);
            if (!ms_pl) continue;
            auto ms_r = decode_mono_script(ms_pl.value(), ms_ref.value().file->file.header.big_endian);
            if (!ms_r) continue;
            if (ms_r.value().class_name == "UniversalRenderPipelineAsset" ||
                ms_r.value().class_name == "HDRenderPipelineAsset") {
                ResolvedAssetRef rp_ref{ggm, &obj, pl_r.value()};
                auto mat_r = self->materialize_object(h, rp_ref, out_err, 0);
                if (mat_r && mat_r.value() && mat_r.value()->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                    self->cached_rp_gc_handle_ = mat_r.value()->gc_handle;
                    proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->resolve_handle(h, self->cached_rp_gc_handle_, &resolved) ==
                            PROSCENIA_SCRIPT_OK &&
                        out_res) {
                        out_res->as.obj = resolved;
                    }
                    log_message(LogLevel::Info,
                                "GraphicsSettings resolved RenderPipelineAsset: " +
                                    ms_r.value().class_name + " (" + mb_r.value().name + ")");
                }
                break;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto graphics_current_rp_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        proscenia_value_t obj_res{};
        const auto st = graphics_current_rp(ud, h, argc, argv, &obj_res, out_err);
        if (st != PROSCENIA_SCRIPT_OK) return st;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res && self && self->cached_rp_gc_handle_ != PROSCENIA_VM_HANDLE_NULL && h &&
            h->vtable->get_gc_handle_intptr) {
            void* p = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, self->cached_rp_gc_handle_, &p) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = p;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto graphics_global_settings = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                       const proscenia_value_t*, proscenia_value_t* out_res,
                                       proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !self->assets_ || !h || !h->vtable || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (self->cached_rp_global_gc_handle_ != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, self->cached_rp_global_gc_handle_, &resolved) ==
                    PROSCENIA_SCRIPT_OK &&
                resolved != PROSCENIA_VM_HANDLE_NULL) {
                if (out_res) out_res->as.obj = resolved;
                return PROSCENIA_SCRIPT_OK;
            }
        }
        if (self->rp_global_lookup_attempted_) {
            return PROSCENIA_SCRIPT_OK;
        }
        self->rp_global_lookup_attempted_ = true;
        auto ggm_r = self->assets_->load_file("globalgamemanagers.assets");
        if (!ggm_r) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* ggm = ggm_r.value();
        for (const auto& obj : ggm->file.objects) {
            if (obj.class_id != 114) continue;
            auto pl_r = ggm->file.object_payload(ggm->raw_bytes, obj);
            if (!pl_r) continue;
            auto mb_r = decode_mono_behaviour_header(pl_r.value(), ggm->file.header.big_endian);
            if (!mb_r || mb_r.value().script.path_id == 0) continue;
            auto ms_ref = self->assets_->resolve_pptr(*ggm, mb_r.value().script);
            if (!ms_ref || ms_ref.value().object->class_id != 115) continue;
            auto ms_pl = ms_ref.value().file->file.object_payload(ms_ref.value().file->raw_bytes,
                                                                 *ms_ref.value().object);
            if (!ms_pl) continue;
            auto ms_r = decode_mono_script(ms_pl.value(), ms_ref.value().file->file.header.big_endian);
            if (!ms_r) continue;
            if (ms_r.value().class_name == "UniversalRenderPipelineGlobalSettings" ||
                ms_r.value().class_name == "HDRenderPipelineGlobalSettings") {
                ResolvedAssetRef gs_ref{ggm, &obj, pl_r.value()};
                auto mat_r = self->materialize_object(h, gs_ref, out_err, 0);
                if (mat_r && mat_r.value() && mat_r.value()->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                    self->cached_rp_global_gc_handle_ = mat_r.value()->gc_handle;
                    proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->resolve_handle(h, self->cached_rp_global_gc_handle_, &resolved) ==
                            PROSCENIA_SCRIPT_OK &&
                        out_res) {
                        out_res->as.obj = resolved;
                    }
                    log_message(LogLevel::Info,
                                "GraphicsSettings resolved global settings: " +
                                    ms_r.value().class_name + " (" + mb_r.value().name + ")");
                }
                break;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_set_sort_order = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->sorting_order = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_get_sort_order = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = n ? n->sorting_order : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_set_sort_layer = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->sorting_layer_id = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_get_sort_layer = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = n ? n->sorting_layer_id : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_set_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->renderer_enabled = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_get_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (!n || n->renderer_enabled) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_set_sprite = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->sr_sprite = self->find_native_mut(extract_native_ptr(h, argv[1]));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_get_sprite_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1 && h->vtable->resolve_handle && out_res) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            if (n && n->sr_sprite && n->sr_sprite->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, n->sr_sprite->gc_handle, &obj) ==
                    PROSCENIA_SCRIPT_OK) {
                    out_res->as.obj = obj;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_get_sprite = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) { out_res->kind = PROSCENIA_VAL_PTR; out_res->as.ptr = nullptr; }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1 && h->vtable->get_gc_handle_intptr && out_res) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            if (n && n->sr_sprite && n->sr_sprite->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                void* p = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, n->sr_sprite->gc_handle, &p) ==
                    PROSCENIA_SCRIPT_OK) {
                    out_res->as.ptr = p;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_set_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                    std::memcpy(&n->sr_color, argv[1].as.ptr, sizeof(Color));
                } else if (argv[1].kind == PROSCENIA_VAL_VEC4) {
                    n->sr_color = Color{argv[1].as.v4.x, argv[1].as.v4.y, argv[1].as.v4.z,
                                        argv[1].as.v4.w};
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_get_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n = (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0]))
                                            : nullptr;
        const Color col = n ? n->sr_color : Color{1.0f, 1.0f, 1.0f, 1.0f};
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &col, sizeof(Color));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC4;
            out_res->as.v4 = {col.r, col.g, col.b, col.a};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_set_flip_x = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->sr_flip_x = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_get_flip_x = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (n && n->sr_flip_x) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_set_flip_y = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->sr_flip_y = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_get_flip_y = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (n && n->sr_flip_y) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_set_size = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                    std::memcpy(&n->sr_size, argv[1].as.ptr, sizeof(Vec2));
                    n->sr_has_size = true;
                } else if (argv[1].kind == PROSCENIA_VAL_VEC2) {
                    n->sr_size = Vec2{argv[1].as.v2.x, argv[1].as.v2.y};
                    n->sr_has_size = true;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_get_size = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec2 sz{0.0f, 0.0f};
        if (const auto* n = (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0]))
                                                : nullptr) {
            if (n->sr_has_size) {
                sz = n->sr_size;
            } else if (n->sr_sprite) {
                const float ppu = n->sr_sprite->sprite_pixels_to_units > 0.0f
                                      ? n->sr_sprite->sprite_pixels_to_units
                                      : 100.0f;
                sz.x = n->sr_sprite->sprite_rect.width / ppu;
                sz.y = n->sr_sprite->sprite_rect.height / ppu;
            }
        }
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &sz, sizeof(Vec2));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC2;
            out_res->as.v2 = {sz.x, sz.y};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_set_draw_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->sr_draw_mode = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_get_draw_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = n ? n->sr_draw_mode : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_set_mask_interaction = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->sr_mask_interaction = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sr_get_mask_interaction = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = n ? n->sr_mask_interaction : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto quality_active_color_space = [](void*, proscenia_script_host_t*, uint32_t,
                                         const proscenia_value_t*, proscenia_value_t* out_res,
                                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0; // ColorSpace.Gamma (public UnityEngine.ColorSpace enum)
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto font_engine_ok = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                             proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0; // FontEngineError.Success (public UnityEngine.TextCore.LowLevel)
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct FontEngineOps {
        static void capture_point_size(void* ud, const proscenia_value_t& v) noexcept {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (!self) return;
            float ps = 0.0f;
            if (v.kind == PROSCENIA_VAL_F32) ps = v.as.f32;
            else if (v.kind == PROSCENIA_VAL_I32 || v.kind == PROSCENIA_VAL_U32) {
                ps = static_cast<float>(v.as.i32);
            }
            if (ps >= 8.0f && ps <= 512.0f) {
                imm_gfx_states()[self].font_engine_point_size = ps;
            }
        }
        static float current_point_size(void* ud) noexcept {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self) {
                if (auto it = imm_gfx_states().find(self); it != imm_gfx_states().end()) {
                    return std::clamp(it->second.font_engine_point_size, 8.0f, 512.0f);
                }
            }
            return 90.0f;
        }
        // Public UnityEngine.TextCore.LowLevel.GlyphMarshallingStruct layout (48 bytes):
        //   uint32 index, GlyphMetrics(5*f32: w, h, bx, by, adv), GlyphRect(4*i32: x, y, w, h),
        //   float scale, int32 atlasIndex.
        struct GlyphMarshalling {
            uint32_t index;
            float width;
            float height;
            float bearing_x;
            float bearing_y;
            float advance;
            int32_t rect_x;
            int32_t rect_y;
            int32_t rect_w;
            int32_t rect_h;
            float scale;
            int32_t atlas_index;
        };
        static_assert(sizeof(GlyphMarshalling) == 48u);
        static GlyphMarshalling synthesize_glyph(uint32_t id, float ps, int32_t rx,
                                                 int32_t ry) noexcept {
            const bool is_ascii = (id < 0x80u);
            const bool is_space = (id == 0x20u || id == 0xA0u);
            const float adv = is_space ? (ps * 0.30f) : (is_ascii ? (ps * 0.55f) : ps);
            const float gw = is_space ? 0.0f : (is_ascii ? (ps * 0.50f) : (ps * 0.92f));
            const float gh = is_space ? 0.0f : (is_ascii ? (ps * 0.78f) : (ps * 0.92f));
            GlyphMarshalling g{};
            g.index = id;
            g.width = gw;
            g.height = gh;
            g.bearing_x = is_space ? 0.0f : (ps * 0.04f);
            g.bearing_y = is_space ? 0.0f : (ps * 0.80f);
            g.advance = adv;
            g.rect_x = rx;
            g.rect_y = ry;
            g.rect_w = static_cast<int32_t>(std::lround(gw));
            g.rect_h = static_cast<int32_t>(std::lround(gh));
            g.scale = 1.0f;
            g.atlas_index = 0;
            return g;
        }
    };
    auto font_engine_load_size_arg1 = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                         const proscenia_value_t* argv, proscenia_value_t* out_res,
                                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) FontEngineOps::capture_point_size(ud, argv[1]);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto font_engine_load_size_arg2 = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                         const proscenia_value_t* argv, proscenia_value_t* out_res,
                                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3) FontEngineOps::capture_point_size(ud, argv[2]);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto font_engine_set_face_size = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1) FontEngineOps::capture_point_size(ud, argv[0]);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto font_engine_get_glyph_index = [](void*, proscenia_script_host_t*, uint32_t argc,
                                          const proscenia_value_t* argv,
                                          proscenia_value_t* out_res,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_U32;
            const uint32_t cp =
                (argc >= 1 && (argv[0].kind == PROSCENIA_VAL_U32 || argv[0].kind == PROSCENIA_VAL_I32))
                    ? argv[0].as.u32
                    : 0u;
            out_res->as.u32 = (cp >= 0x20u) ? cp : 0u;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto font_engine_try_get_glyph = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 0;
        }
        if (argc < 3) return PROSCENIA_SCRIPT_OK;
        const uint32_t id = argv[0].as.u32;
        if (id == 0u) return PROSCENIA_SCRIPT_OK;
        void* glyph_ptr = (argv[2].kind == PROSCENIA_VAL_PTR) ? argv[2].as.ptr : nullptr;
        if (glyph_ptr) {
            const auto g =
                FontEngineOps::synthesize_glyph(id, FontEngineOps::current_point_size(ud), 0, 0);
            std::memcpy(glyph_ptr, &g, sizeof(g));
        }
        if (out_res) out_res->as.b = 1;
        return PROSCENIA_SCRIPT_OK;
    };
    auto font_engine_try_add_glyph = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        // TryAddGlyphToTexture_Internal_Injected(uint glyphIndex, int padding, int packingMode,
        //   GlyphRect[] freeGlyphRects, ref int freeCount, GlyphRect[] usedGlyphRects,
        //   ref int usedCount, int renderMode, IntPtr texture, out GlyphMarshallingStruct glyph)
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 0;
        }
        if (argc < 1) return PROSCENIA_SCRIPT_OK;
        const uint32_t id = argv[0].as.u32;
        if (id == 0u) return PROSCENIA_SCRIPT_OK;
        void* glyph_ptr = (argc >= 10 && argv[9].kind == PROSCENIA_VAL_PTR) ? argv[9].as.ptr
                          : (argc >= 8 && argv[7].kind == PROSCENIA_VAL_PTR) ? argv[7].as.ptr
                                                                             : nullptr;
        if (glyph_ptr) {
            const auto g =
                FontEngineOps::synthesize_glyph(id, FontEngineOps::current_point_size(ud), 1, 1);
            std::memcpy(glyph_ptr, &g, sizeof(g));
        }
        if (out_res) out_res->as.b = 1;
        return PROSCENIA_SCRIPT_OK;
    };
    auto font_engine_populate_zero = [](void*, proscenia_script_host_t*, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        // Populate*MarshallingArray*(..., out int recordCount) -> write 0 and return FontEngineError.Success (0).
        if (argc >= 1 && argv[argc - 1u].kind == PROSCENIA_VAL_PTR && argv[argc - 1u].as.ptr) {
            const int32_t zero = 0;
            std::memcpy(argv[argc - 1u].as.ptr, &zero, sizeof(zero));
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto font_engine_try_add_glyphs = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                         const proscenia_value_t* argv, proscenia_value_t* out_res,
                                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        // TryAddGlyphsToTexture_Internal[_Injected](uint[] glyphIndexes, int padding,
        //   int packingMode, GlyphRect[] freeRects, ref int freeCount, GlyphRect[] usedRects,
        //   ref int usedCount, int renderMode, IntPtr texture, GlyphMarshallingStruct[] glyphs,
        //   ref int glyphCount)
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 0;
        }
        if (!h || argc < 11) return PROSCENIA_SCRIPT_OK;
        const void* id_raw = nullptr;
        size_t id_len = 0, id_esz = 4u;
        const void* out_raw = nullptr;
        size_t out_len = 0, out_esz = sizeof(FontEngineOps::GlyphMarshalling);
        if (argv[0].kind == PROSCENIA_VAL_OBJECT && h->vtable->get_array_data) {
            if (h->vtable->get_array_data(h, argv[0].as.obj, &id_raw, &id_len, &id_esz) !=
                PROSCENIA_SCRIPT_OK) {
                return PROSCENIA_SCRIPT_OK;
            }
        } else if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
            id_raw = span->begin;
            id_len = (span->length > 0) ? static_cast<size_t>(span->length) : 0u;
            id_esz = 4u;
        }
        if (!id_raw || id_esz != 4u) {
            return PROSCENIA_SCRIPT_OK;
        }
        // Copy glyphIndexes locally before calling get_array_data on argv[9], because
        // remote/wire backends (e.g. il2cpp_wire) reuse a single scratch buffer across calls.
        std::vector<uint32_t> ids_copy(id_len);
        if (id_len > 0u) {
            std::memcpy(ids_copy.data(), id_raw, id_len * sizeof(uint32_t));
        }
        if (argv[9].kind == PROSCENIA_VAL_OBJECT && h->vtable->get_array_data) {
            if (h->vtable->get_array_data(h, argv[9].as.obj, &out_raw, &out_len, &out_esz) !=
                PROSCENIA_SCRIPT_OK) {
                return PROSCENIA_SCRIPT_OK;
            }
        } else if (argv[9].kind == PROSCENIA_VAL_PTR && argv[9].as.ptr) {
            const auto* span = static_cast<const ManagedSpanWrapper*>(argv[9].as.ptr);
            out_raw = span->begin;
            out_len = (span->length > 0) ? static_cast<size_t>(span->length) : 0u;
            out_esz = sizeof(FontEngineOps::GlyphMarshalling);
        }
        if (!out_raw || out_esz < sizeof(FontEngineOps::GlyphMarshalling)) {
            return PROSCENIA_SCRIPT_OK;
        }
        const float ps = FontEngineOps::current_point_size(ud);
        const bool write_via_host =
            (argv[9].kind == PROSCENIA_VAL_OBJECT && h->vtable->write_array_data != nullptr);
        std::vector<uint8_t> staged;
        uint8_t* dst_bytes = nullptr;
        if (write_via_host) {
            const size_t cap = std::min(ids_copy.size(), out_len);
            staged.resize(cap * out_esz, 0u);
            dst_bytes = staged.data();
        } else {
            dst_bytes = const_cast<uint8_t*>(static_cast<const uint8_t*>(out_raw));
        }
        int32_t added = 0;
        for (size_t i = 0; i < ids_copy.size() && static_cast<size_t>(added) < out_len; ++i) {
            const uint32_t id = ids_copy[i];
            if (id == 0u) break;
            const auto g = FontEngineOps::synthesize_glyph(id, ps, 1, 1);
            std::memcpy(dst_bytes + static_cast<size_t>(added) * out_esz, &g, sizeof(g));
            ++added;
        }
        if (write_via_host && added > 0) {
            (void)h->vtable->write_array_data(h, argv[9].as.obj, 0u, staged.data(),
                                              static_cast<size_t>(added) * out_esz);
        }
        if (argv[10].kind == PROSCENIA_VAL_PTR && argv[10].as.ptr) {
            std::memcpy(argv[10].as.ptr, &added, sizeof(added));
        }
        if (out_res) out_res->as.b = (added > 0) ? 1 : 0;
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_rt_format = [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
                            proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        // Public UnityEngine.Experimental.Rendering.GraphicsFormat values (minimal subset):
        //   None=0, R8G8B8A8_SRGB=4, R8G8B8A8_UNorm=8, R16G16B16A16_SFloat=48.
        const int32_t rt_fmt =
            (argc >= 1 && (argv[0].kind == PROSCENIA_VAL_I32 || argv[0].kind == PROSCENIA_VAL_U32))
                ? argv[0].as.i32
                : 0;
        const bool is_srgb = (argc >= 2 && argv[1].kind == PROSCENIA_VAL_BOOL && argv[1].as.b != 0);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            if (rt_fmt == 1) out_res->as.i32 = 0;               // Depth -> None
            else if (rt_fmt == 2) out_res->as.i32 = 48;         // ARGBHalf -> R16G16B16A16_SFloat
            else out_res->as.i32 = is_srgb ? 4 : 8;             // ARGB32/Default -> RGBA8
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_tex_format = [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
                             proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        // Public UnityEngine.TextureFormat -> GraphicsFormat subset:
        //   RGB24=3 -> R8G8B8_SRGB(3)/R8G8B8_UNorm(7), RGBAHalf=17 -> R16G16B16A16_SFloat(48),
        //   RGBA32=4/ARGB32=5/BGRA32=14/default -> R8G8B8A8_SRGB(4)/R8G8B8A8_UNorm(8).
        const int32_t tex_fmt =
            (argc >= 1 && (argv[0].kind == PROSCENIA_VAL_I32 || argv[0].kind == PROSCENIA_VAL_U32))
                ? argv[0].as.i32
                : 0;
        const bool is_srgb = (argc >= 2 && argv[1].kind == PROSCENIA_VAL_BOOL && argv[1].as.b != 0);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            if (tex_fmt == 3) out_res->as.i32 = is_srgb ? 3 : 7;
            else if (tex_fmt == 17) out_res->as.i32 = 48;
            else out_res->as.i32 = is_srgb ? 4 : 8;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_depth_from_bits = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        const int32_t bits =
            (argc >= 1 && (argv[0].kind == PROSCENIA_VAL_I32 || argv[0].kind == PROSCENIA_VAL_U32))
                ? argv[0].as.i32
                : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            if (bits <= 0) out_res->as.i32 = 0;         // GraphicsFormat.None
            else if (bits <= 16) out_res->as.i32 = 90;  // D16_UNorm
            else if (bits <= 24) out_res->as.i32 = 93;  // D24_UNorm_S8_UInt
            else out_res->as.i32 = 94;                  // D32_SFloat_S8_UInt
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex_get_graphics_format = [](void*, proscenia_script_host_t*, uint32_t,
                                      const proscenia_value_t*, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 8; // GraphicsFormat.R8G8B8A8_UNorm
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_get_format = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                               proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 4; // TextureFormat.RGBA32 (matches decoded RGBA8 surfaces)
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_min_gles_version = [](void*, proscenia_script_host_t*, uint32_t,
                                   const proscenia_value_t*, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            // Public UnityEngine.Rendering.OpenGLESVersion: OpenGLES30 = 2.
            out_res->as.i32 = 2;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_max_instances = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 1023;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_internal_create = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1 && argv[0].kind == PROSCENIA_VAL_OBJECT &&
            argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL) {
            (void)self->attach_native(h, argv[0].as.obj, 84, "RenderTexture");
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct TempRtPoolOps {
        static NativeAssetObject* acquire(UnityObjectBridge* self, proscenia_script_host_t* h,
                                          uint32_t argc, const proscenia_value_t* argv,
                                          proscenia_error_buf_t* out_err,
                                          proscenia_vm_object_t& out_obj) {
            out_obj = PROSCENIA_VM_HANDLE_NULL;
            if (!self || !h) return nullptr;
            std::array<int32_t, 13> desc{};
            bool has_desc = false;
            if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                std::memcpy(desc.data(), argv[0].as.ptr, sizeof(desc));
                has_desc = true;
            }
            const int32_t req_w = (has_desc && desc[0] > 0) ? desc[0] : 0;
            const int32_t req_h = (has_desc && desc[1] > 0) ? desc[1] : 0;
            const int32_t req_fmt = has_desc ? desc[5] : 0;
            const int32_t req_depth = has_desc ? desc[7] : 0;

            if (h->vtable->resolve_handle) {
                for (auto it = self->temp_rt_pool_.rbegin(); it != self->temp_rt_pool_.rend();
                     ++it) {
                    NativeAssetObject* cand = it->nat;
                    if (!cand || cand->destroyed || cand->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                        continue;
                    }
                    if (it->width == req_w && it->height == req_h &&
                        it->graphics_format == req_fmt && it->depth_format == req_depth) {
                        proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
                        if (h->vtable->resolve_handle(h, cand->gc_handle, &resolved) ==
                                PROSCENIA_SCRIPT_OK &&
                            resolved != PROSCENIA_VM_HANDLE_NULL) {
                            self->temp_rt_pool_.erase(std::next(it).base());
                            if (has_desc) {
                                imm_gfx_states()[self].rt_descriptors[cand] = desc;
                            }
                            out_obj = resolved;
                            return cand;
                        }
                    }
                }
            }
            if (!h->vtable->create_object) return nullptr;
            const auto cls_rt =
                self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "RenderTexture");
            if (cls_rt == PROSCENIA_VM_HANDLE_NULL) return nullptr;
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object(h, cls_rt, &obj, out_err) != PROSCENIA_SCRIPT_OK ||
                obj == PROSCENIA_VM_HANDLE_NULL) {
                return nullptr;
            }
            NativeAssetObject* nat = self->attach_native(h, obj, 84, "TemporaryRenderTexture");
            nat->rt_width = req_w;
            nat->rt_height = req_h;
            nat->rt_graphics_format = req_fmt;
            nat->rt_depth_format = req_depth;
            if (has_desc) {
                imm_gfx_states()[self].rt_descriptors[nat] = desc;
            }
            out_obj = obj;
            return nat;
        }
    };
    auto rt_get_temporary_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !out_res) return PROSCENIA_SCRIPT_OK;
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (TempRtPoolOps::acquire(self, h, argc, argv, out_err, obj) != nullptr) {
            out_res->as.obj = obj;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_temporary_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->get_gc_handle_intptr || !out_res) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        NativeAssetObject* nat = TempRtPoolOps::acquire(self, h, argc, argv, out_err, obj);
        if (!nat || nat->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        void* gc_ptr = nullptr;
        if (h->vtable->get_gc_handle_intptr(h, nat->gc_handle, &gc_ptr) == PROSCENIA_SCRIPT_OK) {
            out_res->as.ptr = gc_ptr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_descriptor = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                std::array<int32_t, 13> desc{};
                std::memcpy(desc.data(), argv[1].as.ptr, sizeof(desc));
                if (desc[0] > 0) nat->rt_width = desc[0];
                if (desc[1] > 0) nat->rt_height = desc[1];
                imm_gfx_states()[self].rt_descriptors[nat] = desc;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_descriptor = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2 || argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
        std::array<int32_t, 13> desc{};
        auto& map = imm_gfx_states()[self].rt_descriptors;
        if (nat && map.count(nat)) {
            desc = map.at(nat);
            if (nat->rt_width > 0) desc[0] = nat->rt_width;
            if (nat->rt_height > 0) desc[1] = nat->rt_height;
        } else {
            // Public UnityEngine.RenderTextureDescriptor 52-byte layout (13 x 32-bit fields):
            // width, height, msaaSamples, volumeDepth, mipCount, graphicsFormat(R8G8B8A8_UNorm=8),
            // stencilFormat(None=0), depthStencilFormat(None=0), dimension(Tex2D=2),
            // shadowSamplingMode(None=2), vrUsage(0), flags(0), memoryless(0).
            desc[0] = (nat && nat->rt_width > 0) ? nat->rt_width : 256;
            desc[1] = (nat && nat->rt_height > 0) ? nat->rt_height : 256;
            desc[2] = 1;
            desc[3] = 1;
            desc[4] = 0;
            desc[5] = 8;
            desc[6] = 0;
            desc[7] = 0;
            desc[8] = 2;
            desc[9] = 2;
        }
        std::memcpy(argv[1].as.ptr, desc.data(), sizeof(desc));
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_width = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                nat->rt_width = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_width = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            void* p = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!p && argc >= 1 && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj && h &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &p);
            }
            const auto* nat = (self && p) ? self->find_native(p) : nullptr;
            out_res->as.i32 = nat ? nat->rt_width : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_height = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                nat->rt_height = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_height = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            void* p = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!p && argc >= 1 && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj && h &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &p);
            }
            const auto* nat = (self && p) ? self->find_native(p) : nullptr;
            out_res->as.i32 = nat ? nat->rt_height : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_gfx_fmt = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                nat->rt_graphics_format = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_gfx_fmt = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* nat =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = nat ? nat->rt_graphics_format : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_depth_fmt = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                nat->rt_depth_format = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_depth_fmt = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* nat =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = nat ? nat->rt_depth_format : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_mip_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                nat->rt_mip_count = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_noop = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                      proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_is_depth_stencil = [](void*, proscenia_script_host_t*, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        const int32_t fmt = (argc >= 1) ? argv[0].as.i32 : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (fmt >= 90 && fmt <= 95) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_is_srgb = [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
                          proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        const int32_t fmt =
            (argc >= 1 && (argv[0].kind == PROSCENIA_VAL_I32 || argv[0].kind == PROSCENIA_VAL_U32))
                ? argv[0].as.i32
                : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (fmt == 4) ? 1 : 0; // R8G8B8A8_SRGB
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto shader_name_to_id = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t id = 0;
        if (self && argc >= 1) {
            std::string key;
            if (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
                key.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
            } else if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
                if (span->begin && span->length > 0) {
                    const auto* u16 = static_cast<const char16_t*>(span->begin);
                    key.reserve(static_cast<size_t>(span->length));
                    for (int32_t i = 0; i < span->length; ++i) {
                        const uint16_t c = static_cast<uint16_t>(u16[i]);
                        key.push_back(c < 0x80u ? static_cast<char>(c) : '?');
                    }
                }
            }
            id = self->intern_shader_prop_id(key);
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = id;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_read_pixels = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 4) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto read_i32 = [](const proscenia_value_t& v) -> int32_t {
            if (v.kind == PROSCENIA_VAL_I32 || v.kind == PROSCENIA_VAL_U32) return v.as.i32;
            if (v.kind == PROSCENIA_VAL_I64 || v.kind == PROSCENIA_VAL_U64) {
                return static_cast<int32_t>(v.as.i64);
            }
            return 0;
        };
        auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!tex || tex->rt_width <= 0 || tex->rt_height <= 0) return PROSCENIA_SCRIPT_OK;
        float sr[4] = {};
        if (argv[1].kind == PROSCENIA_VAL_VEC4) {
            sr[0] = argv[1].as.v4.x;
            sr[1] = argv[1].as.v4.y;
            sr[2] = argv[1].as.v4.z;
            sr[3] = argv[1].as.v4.w;
        } else if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(sr, argv[1].as.ptr, sizeof(sr));
        } else {
            return PROSCENIA_SCRIPT_OK;
        }
        if (!std::isfinite(sr[0]) || !std::isfinite(sr[1]) || !std::isfinite(sr[2]) ||
            !std::isfinite(sr[3]) || sr[2] <= 0.0f || sr[3] <= 0.0f) {
            return PROSCENIA_SCRIPT_OK;
        }
        const int32_t dest_x = read_i32(argv[2]);
        const int32_t dest_y = read_i32(argv[3]);
        const auto* active_rt =
            self->active_rt_ptr_ ? self->find_native(self->active_rt_ptr_) : nullptr;
        uint32_t fw = 0u, fh = 0u;
        std::vector<uint8_t> frame_rgba;
        const uint8_t* src_rgba = nullptr;
        if (active_rt && !active_rt->runtime_rgba.empty() && active_rt->rt_width > 0 &&
            active_rt->rt_height > 0 &&
            active_rt->runtime_rgba.size() >=
                static_cast<size_t>(active_rt->rt_width) *
                    static_cast<size_t>(active_rt->rt_height) * 4u) {
            fw = static_cast<uint32_t>(active_rt->rt_width);
            fh = static_cast<uint32_t>(active_rt->rt_height);
            src_rgba = active_rt->runtime_rgba.data();
        } else {
            if (!self->screen_readback_cb_ || !self->screen_readback_cb_(fw, fh, frame_rgba) ||
                fw == 0u || fh == 0u ||
                frame_rgba.size() < static_cast<size_t>(fw) * static_cast<size_t>(fh) * 4u) {
                return PROSCENIA_SCRIPT_OK;
            }
            src_rgba = frame_rgba.data();
        }
        const int32_t tw = tex->rt_width;
        const int32_t th = tex->rt_height;
        const size_t expected = static_cast<size_t>(tw) * static_cast<size_t>(th) * 4u;
        if (tex->runtime_rgba.size() != expected) {
            tex->runtime_rgba.assign(expected, 0u);
            tex->runtime_rgba_bottom_up = false;
        }
        bridge_detail::clear_runtime_texture_non_readable(self, tex->instance_id);
        // When reading back from an active RenderTexture, map its logical dimensions to the
        // full framebuffer rather than cropping to the bottom-left corner on high-DPI displays.
        const float sw = static_cast<float>(
            (active_rt && active_rt->rt_width > 0)
                ? active_rt->rt_width
                : (self->screen_width_ > 0 ? self->screen_width_ : int32_t(fw)));
        const float sh = static_cast<float>(
            (active_rt && active_rt->rt_height > 0)
                ? active_rt->rt_height
                : (self->screen_height_ > 0 ? self->screen_height_ : int32_t(fh)));
        const float scale_x = static_cast<float>(fw) / sw;
        const float scale_y = static_cast<float>(fh) / sh;
        const int32_t copy_w = std::clamp(static_cast<int32_t>(std::lround(sr[2])), 0, tw - std::max(0, dest_x));
        const int32_t copy_h = std::clamp(static_cast<int32_t>(std::lround(sr[3])), 0, th - std::max(0, dest_y));
        const int32_t dst_x0 = std::max(0, dest_x);
        const int32_t dst_y0 = std::max(0, dest_y);
        for (int32_t dy = 0; dy < copy_h; ++dy) {
            const int32_t unity_dst_y = dst_y0 + dy;
            if (unity_dst_y < 0 || unity_dst_y >= th) continue;
            const int32_t dst_row = tex->runtime_rgba_bottom_up ? unity_dst_y : (th - 1 - unity_dst_y);
            // Map Unity bottom-up source Y (sr[1] + dy) to top-down framebuffer row.
            const float unity_src_y = sr[1] + static_cast<float>(dy) + 0.5f;
            const int32_t src_row = std::clamp(
                static_cast<int32_t>(std::floor((sh - unity_src_y) * scale_y)), 0,
                static_cast<int32_t>(fh) - 1);
            for (int32_t dx = 0; dx < copy_w; ++dx) {
                const int32_t unity_dst_x = dst_x0 + dx;
                if (unity_dst_x < 0 || unity_dst_x >= tw) continue;
                const float unity_src_x = sr[0] + static_cast<float>(dx) + 0.5f;
                const int32_t src_col = std::clamp(
                    static_cast<int32_t>(std::floor(unity_src_x * scale_x)), 0,
                    static_cast<int32_t>(fw) - 1);
                const size_t soff =
                    (static_cast<size_t>(src_row) * static_cast<size_t>(fw) +
                     static_cast<size_t>(src_col)) *
                    4u;
                const size_t doff =
                    (static_cast<size_t>(dst_row) * static_cast<size_t>(tw) +
                     static_cast<size_t>(unity_dst_x)) *
                    4u;
                std::memcpy(tex->runtime_rgba.data() + doff, src_rgba + soff, 4u);
            }
        }
        ++tex->runtime_tex_gen;
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_get_pixel = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        Color col{0.0f, 0.0f, 0.0f, 0.0f};
        const bool has_out_ptr = (argc >= 4 && argv[argc - 1].kind == PROSCENIA_VAL_PTR);
        const uint32_t coord_end = has_out_ptr ? (argc - 1u) : argc;
        auto read_i32 = [](const proscenia_value_t& v) -> int32_t {
            if (v.kind == PROSCENIA_VAL_I32 || v.kind == PROSCENIA_VAL_U32) return v.as.i32;
            if (v.kind == PROSCENIA_VAL_I64 || v.kind == PROSCENIA_VAL_U64) {
                return static_cast<int32_t>(v.as.i64);
            }
            return 0;
        };
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && coord_end >= 3) {
            const int32_t mip = (coord_end >= 4) ? read_i32(argv[coord_end - 3u]) : 0;
            int32_t x = read_i32(argv[coord_end - 2u]);
            int32_t y = read_i32(argv[coord_end - 1u]);
            if (const auto* tex = self->find_native(extract_native_ptr(h, argv[0]));
                mip == 0 && tex && tex->rt_width > 0 && tex->rt_height > 0) {
                const int32_t w = tex->rt_width;
                const int32_t ht = tex->rt_height;
                const size_t expected = static_cast<size_t>(w) * static_cast<size_t>(ht) * 4u;
                if (tex->runtime_rgba.size() >= expected) {
                    x = std::clamp(x, 0, w - 1);
                    y = std::clamp(y, 0, ht - 1);
                    const int32_t row = tex->runtime_rgba_bottom_up ? y : (ht - 1 - y);
                    const size_t off =
                        (static_cast<size_t>(row) * static_cast<size_t>(w) +
                         static_cast<size_t>(x)) *
                        4u;
                    col = Color{static_cast<float>(tex->runtime_rgba[off + 0u]) / 255.0f,
                                static_cast<float>(tex->runtime_rgba[off + 1u]) / 255.0f,
                                static_cast<float>(tex->runtime_rgba[off + 2u]) / 255.0f,
                                static_cast<float>(tex->runtime_rgba[off + 3u]) / 255.0f};
                }
            }
        }
        if (has_out_ptr && argv[argc - 1u].as.ptr) {
            std::memcpy(argv[argc - 1u].as.ptr, &col, sizeof(Color));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC4;
            out_res->as.v4 = {col.r, col.g, col.b, col.a};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_get_pixel_bilinear = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        Color col{0.0f, 0.0f, 0.0f, 0.0f};
        const bool has_out_ptr = (argc >= 4 && argv[argc - 1].kind == PROSCENIA_VAL_PTR);
        const uint32_t coord_end = has_out_ptr ? (argc - 1u) : argc;
        auto read_i32 = [](const proscenia_value_t& v) -> int32_t {
            if (v.kind == PROSCENIA_VAL_I32 || v.kind == PROSCENIA_VAL_U32) return v.as.i32;
            return 0;
        };
        auto read_f32 = [](const proscenia_value_t& v) -> float {
            float f = 0.0f;
            if (v.kind == PROSCENIA_VAL_F32) {
                f = v.as.f32;
            } else if (v.kind == PROSCENIA_VAL_F64) {
                f = static_cast<float>(v.as.f64);
            }
            return std::isfinite(f) ? f : 0.0f;
        };
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && coord_end >= 3) {
            const int32_t mip = (coord_end >= 4) ? read_i32(argv[coord_end - 3u]) : 0;
            const float u = std::clamp(read_f32(argv[coord_end - 2u]), 0.0f, 1.0f);
            const float v = std::clamp(read_f32(argv[coord_end - 1u]), 0.0f, 1.0f);
            if (const auto* tex = self->find_native(extract_native_ptr(h, argv[0]));
                mip == 0 && tex && tex->rt_width > 0 && tex->rt_height > 0) {
                const int32_t w = tex->rt_width;
                const int32_t ht = tex->rt_height;
                const size_t expected = static_cast<size_t>(w) * static_cast<size_t>(ht) * 4u;
                if (tex->runtime_rgba.size() >= expected) {
                    const float fx =
                        std::clamp(u * static_cast<float>(w) - 0.5f, 0.0f, static_cast<float>(w - 1));
                    const float fy = std::clamp(v * static_cast<float>(ht) - 0.5f, 0.0f,
                                                static_cast<float>(ht - 1));
                    const int32_t x0 = static_cast<int32_t>(std::floor(fx));
                    const int32_t y0 = static_cast<int32_t>(std::floor(fy));
                    const int32_t x1 = std::min(x0 + 1, w - 1);
                    const int32_t y1 = std::min(y0 + 1, ht - 1);
                    const float tx = fx - static_cast<float>(x0);
                    const float ty = fy - static_cast<float>(y0);
                    auto sample = [&](int32_t sx, int32_t sy) -> Color {
                        const int32_t row = tex->runtime_rgba_bottom_up ? sy : (ht - 1 - sy);
                        const size_t off =
                            (static_cast<size_t>(row) * static_cast<size_t>(w) +
                             static_cast<size_t>(sx)) *
                            4u;
                        return Color{static_cast<float>(tex->runtime_rgba[off + 0u]) / 255.0f,
                                     static_cast<float>(tex->runtime_rgba[off + 1u]) / 255.0f,
                                     static_cast<float>(tex->runtime_rgba[off + 2u]) / 255.0f,
                                     static_cast<float>(tex->runtime_rgba[off + 3u]) / 255.0f};
                    };
                    const Color c00 = sample(x0, y0);
                    const Color c10 = sample(x1, y0);
                    const Color c01 = sample(x0, y1);
                    const Color c11 = sample(x1, y1);
                    const float w00 = (1.0f - tx) * (1.0f - ty);
                    const float w10 = tx * (1.0f - ty);
                    const float w01 = (1.0f - tx) * ty;
                    const float w11 = tx * ty;
                    col = Color{c00.r * w00 + c10.r * w10 + c01.r * w01 + c11.r * w11,
                                c00.g * w00 + c10.g * w10 + c01.g * w01 + c11.g * w11,
                                c00.b * w00 + c10.b * w10 + c01.b * w01 + c11.b * w11,
                                c00.a * w00 + c10.a * w10 + c01.a * w01 + c11.a * w11};
                }
            }
        }
        if (has_out_ptr && argv[argc - 1u].as.ptr) {
            std::memcpy(argv[argc - 1u].as.ptr, &col, sizeof(Color));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC4;
            out_res->as.v4 = {col.r, col.g, col.b, col.a};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_set_pixel = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto read_i32 = [](const proscenia_value_t& v) -> int32_t {
            if (v.kind == PROSCENIA_VAL_I32 || v.kind == PROSCENIA_VAL_U32) return v.as.i32;
            if (v.kind == PROSCENIA_VAL_I64 || v.kind == PROSCENIA_VAL_U64) {
                return static_cast<int32_t>(v.as.i64);
            }
            return 0;
        };
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 4) return PROSCENIA_SCRIPT_OK;
        Color col{0.0f, 0.0f, 0.0f, 1.0f};
        const auto& carg = argv[argc - 1u];
        if (carg.kind == PROSCENIA_VAL_VEC4) {
            col = Color{carg.as.v4.x, carg.as.v4.y, carg.as.v4.z, carg.as.v4.w};
        } else if (carg.kind == PROSCENIA_VAL_PTR && carg.as.ptr) {
            std::memcpy(&col, carg.as.ptr, sizeof(Color));
        } else {
            return PROSCENIA_SCRIPT_OK;
        }
        const int32_t mip = (argc >= 5) ? read_i32(argv[argc - 4u]) : 0;
        const int32_t x = read_i32(argv[argc - 3u]);
        const int32_t y = read_i32(argv[argc - 2u]);
        if (mip != 0) return PROSCENIA_SCRIPT_OK;
        if (auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]));
            tex && tex->rt_width > 0 && tex->rt_height > 0 && x >= 0 && x < tex->rt_width &&
            y >= 0 && y < tex->rt_height) {
            const size_t expected =
                static_cast<size_t>(tex->rt_width) * static_cast<size_t>(tex->rt_height) * 4u;
            if (tex->runtime_rgba.size() != expected) {
                tex->runtime_rgba.assign(expected, 0u);
                tex->runtime_rgba_bottom_up = true;
            }
            const int32_t row = tex->runtime_rgba_bottom_up ? y : (tex->rt_height - 1 - y);
            const size_t off = (static_cast<size_t>(row) * static_cast<size_t>(tex->rt_width) +
                                static_cast<size_t>(x)) *
                               4u;
            auto to_u8 = [](float f) -> uint8_t {
                return static_cast<uint8_t>(std::lround(std::clamp(f, 0.0f, 1.0f) * 255.0f));
            };
            tex->runtime_rgba[off + 0u] = to_u8(col.r);
            tex->runtime_rgba[off + 1u] = to_u8(col.g);
            tex->runtime_rgba[off + 2u] = to_u8(col.b);
            tex->runtime_rgba[off + 3u] = to_u8(col.a);
            ++tex->runtime_tex_gen;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_set_pixels = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 6 || argv[5].kind != PROSCENIA_VAL_OBJECT ||
            argv[5].as.obj == PROSCENIA_VM_HANDLE_NULL || !h->vtable->get_array_data) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto read_i32 = [](const proscenia_value_t& v) -> int32_t {
            if (v.kind == PROSCENIA_VAL_I32 || v.kind == PROSCENIA_VAL_U32) return v.as.i32;
            if (v.kind == PROSCENIA_VAL_I64 || v.kind == PROSCENIA_VAL_U64) {
                return static_cast<int32_t>(v.as.i64);
            }
            return 0;
        };
        const int32_t rx = read_i32(argv[1]);
        const int32_t ry = read_i32(argv[2]);
        const int32_t rw = read_i32(argv[3]);
        const int32_t rh = read_i32(argv[4]);
        const int32_t mip = (argc >= 7) ? read_i32(argv[6]) : 0;
        if (mip != 0 || rw <= 0 || rh <= 0) return PROSCENIA_SCRIPT_OK;
        auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!tex || tex->rt_width <= 0 || tex->rt_height <= 0) return PROSCENIA_SCRIPT_OK;
        const void* data = nullptr;
        size_t len = 0, esz = 0;
        if (h->vtable->get_array_data(h, argv[5].as.obj, &data, &len, &esz) != PROSCENIA_SCRIPT_OK ||
            !data || esz != sizeof(Color) || len == 0) {
            return PROSCENIA_SCRIPT_OK;
        }
        const size_t expected =
            static_cast<size_t>(tex->rt_width) * static_cast<size_t>(tex->rt_height) * 4u;
        if (tex->runtime_rgba.size() != expected) {
            tex->runtime_rgba.assign(expected, 0u);
            tex->runtime_rgba_bottom_up = true;
        }
        const auto* src = static_cast<const Color*>(data);
        auto to_u8 = [](float f) -> uint8_t {
            if (!std::isfinite(f)) return 0u;
            return static_cast<uint8_t>(std::lround(std::clamp(f, 0.0f, 1.0f) * 255.0f));
        };
        for (int32_t dy = 0; dy < rh; ++dy) {
            const int32_t ty = ry + dy;
            if (ty < 0 || ty >= tex->rt_height) continue;
            const int32_t dst_row = tex->runtime_rgba_bottom_up ? ty : (tex->rt_height - 1 - ty);
            for (int32_t dx = 0; dx < rw; ++dx) {
                const int32_t tx = rx + dx;
                if (tx < 0 || tx >= tex->rt_width) continue;
                const size_t si = static_cast<size_t>(dy) * static_cast<size_t>(rw) +
                                  static_cast<size_t>(dx);
                if (si >= len) continue;
                const size_t off = (static_cast<size_t>(dst_row) * static_cast<size_t>(tex->rt_width) +
                                    static_cast<size_t>(tx)) *
                                   4u;
                tex->runtime_rgba[off + 0u] = to_u8(src[si].r);
                tex->runtime_rgba[off + 1u] = to_u8(src[si].g);
                tex->runtime_rgba[off + 2u] = to_u8(src[si].b);
                tex->runtime_rgba[off + 3u] = to_u8(src[si].a);
            }
        }
        ++tex->runtime_tex_gen;
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_set_all_pixels32 = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 || argv[1].kind != PROSCENIA_VAL_OBJECT ||
            argv[1].as.obj == PROSCENIA_VM_HANDLE_NULL || !h->vtable->get_array_data) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!tex || tex->rt_width <= 0 || tex->rt_height <= 0) return PROSCENIA_SCRIPT_OK;
        const void* data = nullptr;
        size_t len = 0, esz = 0;
        if (h->vtable->get_array_data(h, argv[1].as.obj, &data, &len, &esz) == PROSCENIA_SCRIPT_OK &&
            data && esz == 4u && len > 0) {
            const size_t expected =
                static_cast<size_t>(tex->rt_width) * static_cast<size_t>(tex->rt_height) * 4u;
            const size_t copy_bytes = std::min(expected, len * 4u);
            tex->runtime_rgba.resize(expected, 0u);
            bridge_detail::clear_runtime_texture_non_readable(self, tex->instance_id);
            // Unity Texture2D pixel arrays are bottom-to-top; flip rows to top-down RGBA8.
            const size_t row_bytes = static_cast<size_t>(tex->rt_width) * 4u;
            const auto* src = static_cast<const uint8_t*>(data);
            const size_t rows = std::min(static_cast<size_t>(tex->rt_height), copy_bytes / row_bytes);
            for (size_t y = 0; y < rows; ++y) {
                const size_t dst_y = static_cast<size_t>(tex->rt_height) - 1u - y;
                std::memcpy(tex->runtime_rgba.data() + dst_y * row_bytes, src + y * row_bytes,
                            row_bytes);
            }
            tex->runtime_rgba_bottom_up = false;
            ++tex->runtime_tex_gen;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_apply = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (auto* self = static_cast<UnityObjectBridge*>(ud); self && argc >= 1) {
            if (auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                ++tex->runtime_tex_gen;
                // Unity Texture2D.ApplyImpl(bool updateMipmaps, bool makeNoLongerReadable):
                // record non-readable intent so PlayerFrameRenderer releases runtime_rgba
                // immediately after uploading pixels to the GPU.
                const bool make_non_readable =
                    argc >= 3 &&
                    ((argv[2].kind == PROSCENIA_VAL_BOOL && argv[2].as.b != 0) ||
                     (argv[2].kind == PROSCENIA_VAL_I32 && argv[2].as.i32 != 0));
                if (make_non_readable && tex->class_id == 28 && !tex->runtime_rgba.empty()) {
                    bridge_detail::mark_runtime_texture_non_readable(
                        self, tex->instance_id, tex->runtime_tex_gen);
                } else {
                    bridge_detail::clear_runtime_texture_non_readable(self, tex->instance_id);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_target_tex_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !out_res || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* cam = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!cam) return PROSCENIA_SCRIPT_OK;
        if (!cam->cam_target_texture && h->vtable->create_object) {
            const auto cls_rt =
                self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "RenderTexture");
            if (cls_rt != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t rt_obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_object(h, cls_rt, &rt_obj, out_err) == PROSCENIA_SCRIPT_OK &&
                    rt_obj != PROSCENIA_VM_HANDLE_NULL) {
                    auto* rt_nat = self->attach_native(h, rt_obj, 84, "CameraTargetRT");
                    rt_nat->rt_width = 1280;
                    rt_nat->rt_height = 720;
                    cam->cam_target_texture = rt_nat;
                }
            }
        }
        if (cam->cam_target_texture &&
            cam->cam_target_texture->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, cam->cam_target_texture->gc_handle, &obj) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_target_tex = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* cam = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                cam->cam_target_texture = self->find_native_mut(extract_native_ptr(h, argv[1]));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_get_ppu = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        float ppu = 100.0f;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                ppu = n->sprite_pixels_to_units > 0.0f ? n->sprite_pixels_to_units : 100.0f;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = ppu;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_create_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 8 || !h->vtable->create_object ||
            self->cls_sprite_ == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]));
        proscenia_vm_object_t sp_obj = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object(h, self->cls_sprite_, &sp_obj, out_err) != PROSCENIA_SCRIPT_OK ||
            sp_obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* sp = self->attach_native(h, sp_obj, 213, tex ? tex->name_utf8 : "RuntimeSprite");
        if (sp) {
            sp->sprite_texture = tex;
            if (tex) {
                sp->sprite_tex_file_key = tex->file_key;
                sp->sprite_tex_path_id = tex->path_id;
                sp->sprite_tex_w = tex->rt_width > 0 ? static_cast<uint32_t>(tex->rt_width) : 0u;
                sp->sprite_tex_h = tex->rt_height > 0 ? static_cast<uint32_t>(tex->rt_height) : 0u;
            }
            if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                std::memcpy(&sp->sprite_rect, argv[1].as.ptr, sizeof(Rect));
            }
            if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                std::memcpy(&sp->sprite_pivot, argv[2].as.ptr, sizeof(Vec2));
            }
            if (argv[3].kind == PROSCENIA_VAL_F32) {
                sp->sprite_pixels_to_units = argv[3].as.f32;
            }
            if (argv[6].kind == PROSCENIA_VAL_PTR && argv[6].as.ptr) {
                std::memcpy(&sp->sprite_border, argv[6].as.ptr, sizeof(Vec4));
            }
        }
        // Unity 6000.x CreateSprite_Injected takes IntPtr texture and returns IntPtr GCHandle
        // decoded by UnmarshalUnityObject<Sprite>; older Unity takes/returns managed objects.
        if (out_res) {
            if (argv[0].kind == PROSCENIA_VAL_PTR && sp && sp->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
                h->vtable->get_gc_handle_intptr) {
                void* gc_ptr = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, sp->gc_handle, &gc_ptr) ==
                    PROSCENIA_SCRIPT_OK) {
                    out_res->kind = PROSCENIA_VAL_PTR;
                    out_res->as.ptr = gc_ptr;
                } else {
                    out_res->kind = PROSCENIA_VAL_PTR;
                    out_res->as.ptr = nullptr;
                }
            } else {
                out_res->kind = PROSCENIA_VAL_OBJECT;
                out_res->as.obj = sp_obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_get_writable_image_data = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!tex || tex->rt_width <= 0 || tex->rt_height <= 0) return PROSCENIA_SCRIPT_OK;
        const size_t sz =
            static_cast<size_t>(tex->rt_width) * static_cast<size_t>(tex->rt_height) * 4u;
        if (tex->runtime_rgba.size() != sz) {
            tex->runtime_rgba.assign(sz, 0u);
        }
        bridge_detail::clear_runtime_texture_non_readable(self, tex->instance_id);
        // Unity GetWritableImageData/GetRawTextureData expose bottom-to-top rows.
        tex->runtime_rgba_bottom_up = true;
        ++tex->runtime_tex_gen;
        if (out_res) out_res->as.ptr = tex->runtime_rgba.data();
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_get_raw_image_data_size = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        uint64_t sz = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1) {
            if (const auto* tex = self->find_native(extract_native_ptr(h, argv[0]));
                tex && tex->rt_width > 0 && tex->rt_height > 0) {
                sz = static_cast<uint64_t>(tex->rt_width) *
                     static_cast<uint64_t>(tex->rt_height) * 4u;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_U64;
            out_res->as.u64 = sz;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_get_raw_texture_data = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                         const proscenia_value_t* argv, proscenia_value_t* out_res,
                                         proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->create_byte_array || argc < 1) return PROSCENIA_SCRIPT_OK;
        auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!tex || tex->rt_width <= 0 || tex->rt_height <= 0) return PROSCENIA_SCRIPT_OK;
        const size_t w = static_cast<size_t>(tex->rt_width);
        const size_t ht = static_cast<size_t>(tex->rt_height);
        const size_t row_bytes = w * 4u;
        const size_t sz = row_bytes * ht;
        if (tex->runtime_rgba.size() != sz) {
            tex->runtime_rgba.assign(sz, 0u);
        }
        // Unity Texture2D.GetRawTextureData returns bottom-to-top rows matching the texture format.
        std::vector<uint8_t> out_bytes;
        const uint8_t* src = tex->runtime_rgba.data();
        size_t out_sz = sz;
        if (tex->runtime_rgb24) {
            const size_t rgb_row = w * 3u;
            out_sz = rgb_row * ht;
            out_bytes.resize(out_sz);
            for (size_t y = 0; y < ht; ++y) {
                const size_t src_y = tex->runtime_rgba_bottom_up ? y : (ht - 1u - y);
                const uint8_t* sr = tex->runtime_rgba.data() + src_y * row_bytes;
                uint8_t* dr = out_bytes.data() + y * rgb_row;
                for (size_t x = 0; x < w; ++x) {
                    dr[x * 3u + 0u] = sr[x * 4u + 0u];
                    dr[x * 3u + 1u] = sr[x * 4u + 1u];
                    dr[x * 3u + 2u] = sr[x * 4u + 2u];
                }
            }
            src = out_bytes.data();
        } else if (!tex->runtime_rgba_bottom_up) {
            out_bytes.resize(sz);
            for (size_t y = 0; y < ht; ++y) {
                std::memcpy(out_bytes.data() + y * row_bytes,
                            tex->runtime_rgba.data() + (ht - 1u - y) * row_bytes, row_bytes);
            }
            src = out_bytes.data();
        }
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        if (out_res &&
            h->vtable->create_byte_array(h, src, out_sz, &arr, out_err) == PROSCENIA_SCRIPT_OK) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = arr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_reinitialize_impl = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        bool ok = false;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 3) {
            if (auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (argv[1].kind == PROSCENIA_VAL_I32 && argv[1].as.i32 >= 0) {
                    tex->rt_width = argv[1].as.i32;
                }
                if (argv[2].kind == PROSCENIA_VAL_I32 && argv[2].as.i32 >= 0) {
                    tex->rt_height = argv[2].as.i32;
                }
                std::vector<uint8_t>().swap(tex->runtime_rgba);
                bridge_detail::clear_runtime_texture_non_readable(self, tex->instance_id);
                ++tex->runtime_tex_gen;
                ok = true;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = ok ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_reinitialize_gfx_fmt_impl = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                              const proscenia_value_t* argv,
                                              proscenia_value_t* out_res,
                                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        bool ok = false;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 3) {
            if (auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (argv[1].kind == PROSCENIA_VAL_I32 && argv[1].as.i32 >= 0) {
                    tex->rt_width = argv[1].as.i32;
                }
                if (argv[2].kind == PROSCENIA_VAL_I32 && argv[2].as.i32 >= 0) {
                    tex->rt_height = argv[2].as.i32;
                }
                if (argc >= 4 &&
                    (argv[3].kind == PROSCENIA_VAL_I32 || argv[3].kind == PROSCENIA_VAL_U32)) {
                    const int32_t gfx_fmt = argv[3].as.i32;
                    // Public GraphicsFormat values: R8G8B8_SRGB=3, R8G8B8_UNorm=7.
                    tex->runtime_rgb24 = (gfx_fmt == 3 || gfx_fmt == 7);
                }
                std::vector<uint8_t>().swap(tex->runtime_rgba);
                bridge_detail::clear_runtime_texture_non_readable(self, tex->instance_id);
                ++tex->runtime_tex_gen;
                ok = true;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = ok ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_reinitialize_tex_fmt_impl = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                              const proscenia_value_t* argv,
                                              proscenia_value_t* out_res,
                                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        bool ok = false;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 3) {
            if (auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (argv[1].kind == PROSCENIA_VAL_I32 && argv[1].as.i32 >= 0) {
                    tex->rt_width = argv[1].as.i32;
                }
                if (argv[2].kind == PROSCENIA_VAL_I32 && argv[2].as.i32 >= 0) {
                    tex->rt_height = argv[2].as.i32;
                }
                if (argc >= 4 &&
                    (argv[3].kind == PROSCENIA_VAL_I32 || argv[3].kind == PROSCENIA_VAL_U32)) {
                    // Public TextureFormat.RGB24 = 3.
                    tex->runtime_rgb24 = (argv[3].as.i32 == 3);
                }
                std::vector<uint8_t>().swap(tex->runtime_rgba);
                bridge_detail::clear_runtime_texture_non_readable(self, tex->instance_id);
                ++tex->runtime_tex_gen;
                ok = true;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = ok ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_internal_create = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 3 && argv[0].kind == PROSCENIA_VAL_OBJECT &&
            argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL) {
            auto* nat = self->attach_native(h, argv[0].as.obj, 28, "RuntimeTexture2D");
            if (nat) {
                nat->rt_width = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 4;
                nat->rt_height = (argv[2].kind == PROSCENIA_VAL_I32) ? argv[2].as.i32 : 4;
                // Unity 2018.2 Internal_CreateImpl(mono, w, h, GraphicsFormat, flags, nativeTex);
                // Unity 2019+ inserts mipCount at index 3.
                const uint32_t fmt_idx = (argc >= 7u) ? 4u : 3u;
                if (argc > fmt_idx &&
                    (argv[fmt_idx].kind == PROSCENIA_VAL_I32 ||
                     argv[fmt_idx].kind == PROSCENIA_VAL_U32)) {
                    const int32_t gfx_fmt = argv[fmt_idx].as.i32;
                    // Public GraphicsFormat values: R8G8B8_SRGB=3, R8G8B8_UNorm=7.
                    nat->runtime_rgb24 = (gfx_fmt == 3 || gfx_fmt == 7);
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_builtin_obj = [](void* ud, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
                                proscenia_value_t* out_res,
                                proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->create_object || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (self->builtin_white_tex_gc_ == PROSCENIA_VM_HANDLE_NULL) {
            const auto cls_t2d =
                self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Texture2D");
            if (cls_t2d != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_object(h, cls_t2d, &obj, out_err) == PROSCENIA_SCRIPT_OK &&
                    obj != PROSCENIA_VM_HANDLE_NULL) {
                    NativeAssetObject* w = self->attach_native(h, obj, 28, "UnityWhite");
                    w->rt_width = 4;
                    w->rt_height = 4;
                    self->builtin_white_tex_gc_ = w->gc_handle;
                }
            }
        }
        if (self->builtin_white_tex_gc_ != PROSCENIA_VM_HANDLE_NULL && out_res) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, self->builtin_white_tex_gc_, &obj) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_builtin = [](void* ud, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
                            proscenia_value_t* out_res,
                            proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->create_object || !h->vtable->get_gc_handle_intptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (self->builtin_white_tex_gc_ == PROSCENIA_VM_HANDLE_NULL) {
            const auto cls_t2d =
                self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Texture2D");
            if (cls_t2d != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_object(h, cls_t2d, &obj, out_err) == PROSCENIA_SCRIPT_OK &&
                    obj != PROSCENIA_VM_HANDLE_NULL) {
                    NativeAssetObject* w = self->attach_native(h, obj, 28, "UnityWhite");
                    w->rt_width = 4;
                    w->rt_height = 4;
                    self->builtin_white_tex_gc_ = w->gc_handle;
                }
            }
        }
        if (self->builtin_white_tex_gc_ != PROSCENIA_VM_HANDLE_NULL && out_res) {
            void* ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, self->builtin_white_tex_gc_, &ptr) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_compute_crc = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t crc = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            void* p = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!p && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj && h &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &p);
            }
            if (const auto* nat = p ? self->find_native(p) : nullptr) {
                crc = nat->instance_id;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = crc;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_get_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        Color out{1.0f, 1.0f, 1.0f, 1.0f};
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* mat = self->find_native(extract_native_ptr(h, argv[0]))) {
                const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
                if (auto it = self->material_colors_.find(mat); it != self->material_colors_.end()) {
                    for (const auto& kv : it->second) {
                        if (kv.first == name_id) {
                            out = kv.second;
                            break;
                        }
                    }
                }
            }
        }
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, &out, sizeof(out));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC4;
            out_res->as.v4 = {out.r, out.g, out.b, out.a};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_set_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 3) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* mat = self->find_native(extract_native_ptr(h, argv[0]));
        if (!mat) return PROSCENIA_SCRIPT_OK;
        const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        Color col{};
        if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(&col, argv[2].as.ptr, sizeof(col));
        } else if (argv[2].kind == PROSCENIA_VAL_VEC4) {
            col = Color{argv[2].as.v4.x, argv[2].as.v4.y, argv[2].as.v4.z, argv[2].as.v4.w};
        } else {
            return PROSCENIA_SCRIPT_OK;
        }
        auto& slots = self->material_colors_[mat];
        bool found = false;
        for (auto& kv : slots) {
            if (kv.first == name_id) { kv.second = col; found = true; break; }
        }
        if (!found) slots.emplace_back(name_id, col);
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_set_float = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 3) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* mat = self->find_native(extract_native_ptr(h, argv[0]));
        if (!mat) return PROSCENIA_SCRIPT_OK;
        const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        const float val = (argv[2].kind == PROSCENIA_VAL_F32) ? argv[2].as.f32 : 0.0f;
        auto& slots = self->material_floats_[mat];
        bool found = false;
        for (auto& kv : slots) {
            if (kv.first == name_id) { kv.second = val; found = true; break; }
        }
        if (!found) slots.emplace_back(name_id, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_get_float = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        float val = 0.0f;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* mat = self->find_native(extract_native_ptr(h, argv[0]))) {
                const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
                if (auto it = self->material_floats_.find(mat); it != self->material_floats_.end()) {
                    for (const auto& kv : it->second) {
                        if (kv.first == name_id) { val = kv.second; break; }
                    }
                }
            }
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = val; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_set_int = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 3) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* mat = self->find_native(extract_native_ptr(h, argv[0]));
        if (!mat) return PROSCENIA_SCRIPT_OK;
        const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        const int32_t val = argv[2].as.i32;
        auto& slots = self->material_ints_[mat];
        bool found = false;
        for (auto& kv : slots) {
            if (kv.first == name_id) { kv.second = val; found = true; break; }
        }
        if (!found) slots.emplace_back(name_id, val);
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_get_int = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t val = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* mat = self->find_native(extract_native_ptr(h, argv[0]))) {
                const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
                if (auto it = self->material_ints_.find(mat); it != self->material_ints_.end()) {
                    for (const auto& kv : it->second) {
                        if (kv.first == name_id) { val = kv.second; break; }
                    }
                }
            }
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = val; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_has_property = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        uint8_t has = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            const auto* mat = self->find_native(extract_native_ptr(h, argv[0]));
            int32_t pid = -1;
            if (argv[1].kind == PROSCENIA_VAL_I32) {
                pid = argv[1].as.i32;
            } else {
                const std::string pname = uwr_read_span_or_str(argv[1]);
                if (!pname.empty()) {
                    if (auto it = self->shader_prop_ids_.find(pname);
                        it != self->shader_prop_ids_.end()) {
                        pid = it->second;
                    }
                }
            }
            if (mat && pid > 0) {
                auto check = [&](const auto& map) {
                    if (auto it = map.find(mat); it != map.end()) {
                        for (const auto& kv : it->second) {
                            if (kv.first == pid) return true;
                        }
                    }
                    return false;
                };
                if (check(self->material_textures_) || check(self->material_floats_) ||
                    check(self->material_colors_) || check(self->material_ints_)) {
                    has = 1;
                }
            }
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = has; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_set_offset = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
        Vec2 v{};
        if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(&v, argv[2].as.ptr, sizeof(Vec2));
        } else if (argv[2].kind == PROSCENIA_VAL_VEC2) {
            v = Vec2{argv[2].as.v2.x, argv[2].as.v2.y};
        } else {
            return PROSCENIA_SCRIPT_OK;
        }
        if (const NativeAssetObject* mat = self->find_native(extract_native_ptr(h, argv[0]))) {
            const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
            auto& slots = self->material_tex_offsets_[mat];
            for (auto& kv : slots) {
                if (kv.first == name_id) {
                    kv.second = v;
                    return PROSCENIA_SCRIPT_OK;
                }
            }
            slots.emplace_back(name_id, v);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_set_scale = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
        Vec2 v{};
        if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(&v, argv[2].as.ptr, sizeof(Vec2));
        } else if (argv[2].kind == PROSCENIA_VAL_VEC2) {
            v = Vec2{argv[2].as.v2.x, argv[2].as.v2.y};
        } else {
            return PROSCENIA_SCRIPT_OK;
        }
        if (const NativeAssetObject* mat = self->find_native(extract_native_ptr(h, argv[0]))) {
            const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
            auto& slots = self->material_tex_scales_[mat];
            for (auto& kv : slots) {
                if (kv.first == name_id) {
                    kv.second = v;
                    return PROSCENIA_SCRIPT_OK;
                }
            }
            slots.emplace_back(name_id, v);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_get_offset = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        Vec2 out{0.0f, 0.0f};
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const NativeAssetObject* mat =
                    self->find_native(extract_native_ptr(h, argv[0]))) {
                const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
                if (auto it = self->material_tex_offsets_.find(mat);
                    it != self->material_tex_offsets_.end()) {
                    for (const auto& kv : it->second) {
                        if (kv.first == name_id) {
                            out = kv.second;
                            break;
                        }
                    }
                }
            }
        }
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, &out, sizeof(Vec2));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC2;
            out_res->as.v2 = {out.x, out.y};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_get_scale = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        Vec2 out{1.0f, 1.0f};
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const NativeAssetObject* mat =
                    self->find_native(extract_native_ptr(h, argv[0]))) {
                const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
                if (auto it = self->material_tex_scales_.find(mat);
                    it != self->material_tex_scales_.end()) {
                    for (const auto& kv : it->second) {
                        if (kv.first == name_id) {
                            out = kv.second;
                            break;
                        }
                    }
                }
            }
        }
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, &out, sizeof(Vec2));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC2;
            out_res->as.v2 = {out.x, out.y};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    // Returns Unity public _ST layout: Vector4(scale.x, scale.y, offset.x, offset.y).
    auto mat_get_scale_and_offset = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        Vec2 scale{1.0f, 1.0f};
        Vec2 offset{0.0f, 0.0f};
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const NativeAssetObject* mat =
                    self->find_native(extract_native_ptr(h, argv[0]))) {
                const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
                if (auto it = self->material_tex_scales_.find(mat);
                    it != self->material_tex_scales_.end()) {
                    for (const auto& kv : it->second) {
                        if (kv.first == name_id) {
                            scale = kv.second;
                            break;
                        }
                    }
                }
                if (auto it = self->material_tex_offsets_.find(mat);
                    it != self->material_tex_offsets_.end()) {
                    for (const auto& kv : it->second) {
                        if (kv.first == name_id) {
                            offset = kv.second;
                            break;
                        }
                    }
                }
            }
        }
        const Vec4 st{scale.x, scale.y, offset.x, offset.y};
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, &st, sizeof(st));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC4;
            out_res->as.v4 = {st.x, st.y, st.z, st.w};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_minus_one_i32 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = -1; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_one_i32 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                           proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = 1; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_create = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_OBJECT &&
            argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL) {
            std::string mname = "Material";
            const NativeAssetObject* src_mat = nullptr;
            if (argc >= 2) {
                src_mat = self->find_native(extract_native_ptr(h, argv[1]));
                if (src_mat && src_mat->class_id == 21 && !src_mat->name_utf8.empty()) {
                    mname = src_mat->name_utf8;
                }
            }
            NativeAssetObject* dst_mat = self->attach_native(h, argv[0].as.obj, 21, mname);
            if (src_mat && src_mat->class_id == 21 && dst_mat) {
                dst_mat->mat_shader_name = src_mat->mat_shader_name;
                dst_mat->mat_blend_mode = src_mat->mat_blend_mode;
                dst_mat->mat_has_explicit_blend = src_mat->mat_has_explicit_blend;
                if (auto it = self->material_textures_.find(src_mat);
                    it != self->material_textures_.end()) {
                    self->material_textures_[dst_mat] = it->second;
                }
                if (auto it = self->material_colors_.find(src_mat);
                    it != self->material_colors_.end()) {
                    self->material_colors_[dst_mat] = it->second;
                }
                if (auto it = self->material_floats_.find(src_mat);
                    it != self->material_floats_.end()) {
                    self->material_floats_[dst_mat] = it->second;
                }
                if (auto it = self->material_ints_.find(src_mat);
                    it != self->material_ints_.end()) {
                    self->material_ints_[dst_mat] = it->second;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mpb_create_impl = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = new NativePropBlock();
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mpb_destroy_impl = [](void*, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            delete static_cast<NativePropBlock*>(argv[0].as.ptr);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mpb_clear = [](void*, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
                        proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                auto* mpb = static_cast<NativePropBlock*>(p);
                mpb->floats.clear();
                mpb->ints.clear();
                mpb->colors.clear();
                mpb->textures.clear();
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mpb_set_float = [](void*, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                auto* mpb = static_cast<NativePropBlock*>(p);
                const int32_t pid = argv[1].as.i32;
                const float val = argv[2].as.f32;
                for (auto& kv : mpb->floats) {
                    if (kv.first == pid) {
                        kv.second = val;
                        return PROSCENIA_SCRIPT_OK;
                    }
                }
                mpb->floats.emplace_back(pid, val);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mpb_set_int = [](void*, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                auto* mpb = static_cast<NativePropBlock*>(p);
                const int32_t pid = argv[1].as.i32;
                const int32_t val = argv[2].as.i32;
                for (auto& kv : mpb->ints) {
                    if (kv.first == pid) {
                        kv.second = val;
                        return PROSCENIA_SCRIPT_OK;
                    }
                }
                mpb->ints.emplace_back(pid, val);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mpb_set_color = [](void*, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                Color col{};
                if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                    std::memcpy(&col, argv[2].as.ptr, sizeof(col));
                } else if (argv[2].kind == PROSCENIA_VAL_VEC4) {
                    col = Color{argv[2].as.v4.x, argv[2].as.v4.y, argv[2].as.v4.z,
                                argv[2].as.v4.w};
                } else {
                    return PROSCENIA_SCRIPT_OK;
                }
                auto* mpb = static_cast<NativePropBlock*>(p);
                const int32_t pid = argv[1].as.i32;
                for (auto& kv : mpb->colors) {
                    if (kv.first == pid) {
                        kv.second = col;
                        return PROSCENIA_SCRIPT_OK;
                    }
                }
                mpb->colors.emplace_back(pid, col);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mpb_set_texture = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 3) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                auto* mpb = static_cast<NativePropBlock*>(p);
                const int32_t pid = argv[1].as.i32;
                void* tp = extract_native_ptr(h, argv[2]);
                const NativeAssetObject* tex = tp ? self->find_native(tp) : nullptr;
                for (auto& kv : mpb->textures) {
                    if (kv.first == pid) {
                        kv.second = tex;
                        return PROSCENIA_SCRIPT_OK;
                    }
                }
                mpb->textures.emplace_back(pid, tex);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    // Modern Unity Mesh buffer state (SetVertexBufferParams / SetVertexBufferData /
    // SetIndexBufferParams / SetIndexBufferData / SetSubMesh) for SpriteDicing & custom meshes.
    struct MeshBufferAttr {
        int32_t attribute = 0; // VertexAttribute: Position=0, Color=3, TexCoord0=4
        int32_t format = 0;    // VertexAttributeFormat: Float32=0, Float16=1, UNorm8=2
        int32_t dimension = 0;
        int32_t stream = 0;
        uint32_t offset = 0;
    };
    struct MeshBufferState {
        int32_t vertex_count = 0;
        int32_t index_count = 0;
        int32_t index_format = 0; // IndexFormat: UInt16=0, UInt32=1
        uint32_t stream_strides[4]{0, 0, 0, 0};
        std::vector<MeshBufferAttr> attrs;
        std::vector<uint8_t> stream_bytes[4];
        std::vector<uint8_t> index_bytes;
    };
    static auto mesh_buf_states =
        []() -> std::unordered_map<const NativeAssetObject*, MeshBufferState>& {
        static std::unordered_map<const NativeAssetObject*, MeshBufferState> states;
        return states;
    };
    static auto half_to_float = [](uint16_t h) -> float {
        const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
        const uint32_t exp = (h >> 10) & 0x1Fu;
        const uint32_t mant = h & 0x03FFu;
        uint32_t bits = 0;
        if (exp == 0u) {
            if (mant == 0u) {
                bits = sign;
            } else {
                uint32_t e = 127u - 14u;
                uint32_t m = mant;
                while ((m & 0x0400u) == 0u) {
                    m <<= 1;
                    --e;
                }
                m &= 0x03FFu;
                bits = sign | (e << 23) | (m << 13);
            }
        } else if (exp == 31u) {
            bits = sign | 0x7F800000u | (mant << 13);
        } else {
            bits = sign | ((exp + (127u - 15u)) << 23) | (mant << 13);
        }
        float out = 0.0f;
        std::memcpy(&out, &bits, sizeof(out));
        return out;
    };
    static auto attr_component_size = [](int32_t fmt) -> uint32_t {
        switch (fmt) {
            case 0:
            case 10:
            case 11:
                return 4u;
            case 1:
            case 4:
            case 5:
            case 8:
            case 9:
                return 2u;
            case 2:
            case 3:
            case 6:
            case 7:
                return 1u;
            default:
                return 4u;
        }
    };
    static auto unpack_mesh_stream_to_data = [](const MeshBufferState& st, int32_t stream,
                                                UnityObjectBridge::NativeMeshData& md) {
        if (stream < 0 || stream >= 4 || st.vertex_count <= 0) return;
        const uint32_t stride = st.stream_strides[stream];
        const auto& bytes = st.stream_bytes[stream];
        if (stride == 0u || bytes.empty()) return;
        const size_t vc = std::min(static_cast<size_t>(st.vertex_count), bytes.size() / stride);
        if (vc == 0u) return;
        auto read_comp = [&](const uint8_t* p, int32_t fmt, int32_t idx) -> float {
            if (fmt == 0) {
                float v = 0.0f;
                std::memcpy(&v, p + static_cast<size_t>(idx) * 4u, 4u);
                return v;
            }
            if (fmt == 1) {
                uint16_t hv = 0;
                std::memcpy(&hv, p + static_cast<size_t>(idx) * 2u, 2u);
                return half_to_float(hv);
            }
            if (fmt == 2) {
                return static_cast<float>(p[idx]) / 255.0f;
            }
            if (fmt == 4) {
                uint16_t uv = 0;
                std::memcpy(&uv, p + static_cast<size_t>(idx) * 2u, 2u);
                return static_cast<float>(uv) / 65535.0f;
            }
            return 0.0f;
        };
        for (const auto& a : st.attrs) {
            if (a.stream != stream) continue;
            const uint32_t csz = attr_component_size(a.format);
            if (a.dimension <= 0 || a.offset + csz * static_cast<uint32_t>(a.dimension) > stride) {
                continue;
            }
            if (a.attribute == 0) {
                md.positions.resize(vc);
                for (size_t i = 0; i < vc; ++i) {
                    const uint8_t* p = bytes.data() + i * stride + a.offset;
                    md.positions[i] = Vec3{
                        read_comp(p, a.format, 0),
                        (a.dimension >= 2) ? read_comp(p, a.format, 1) : 0.0f,
                        (a.dimension >= 3) ? read_comp(p, a.format, 2) : 0.0f,
                    };
                }
            } else if (a.attribute == 4) {
                md.uvs.resize(vc);
                for (size_t i = 0; i < vc; ++i) {
                    const uint8_t* p = bytes.data() + i * stride + a.offset;
                    md.uvs[i] = Vec2{
                        read_comp(p, a.format, 0),
                        (a.dimension >= 2) ? read_comp(p, a.format, 1) : 0.0f,
                    };
                }
            } else if (a.attribute == 3) {
                md.colors.resize(vc);
                for (size_t i = 0; i < vc; ++i) {
                    const uint8_t* p = bytes.data() + i * stride + a.offset;
                    md.colors[i] = Color{
                        read_comp(p, a.format, 0),
                        (a.dimension >= 2) ? read_comp(p, a.format, 1) : 1.0f,
                        (a.dimension >= 3) ? read_comp(p, a.format, 2) : 1.0f,
                        (a.dimension >= 4) ? read_comp(p, a.format, 3) : 1.0f,
                    };
                }
            }
        }
    };
    static auto unpack_mesh_indices_to_data = [](const MeshBufferState& st,
                                                 UnityObjectBridge::NativeMeshData& md,
                                                 int32_t index_start, int32_t index_count,
                                                 int32_t base_vertex) {
        const size_t isz = (st.index_format == 1) ? 4u : 2u;
        const size_t total = st.index_bytes.size() / isz;
        const size_t start = (index_start > 0) ? static_cast<size_t>(index_start) : 0u;
        if (start >= total) {
            md.indices.clear();
            return;
        }
        const size_t avail = total - start;
        const size_t cnt =
            (index_count > 0) ? std::min(static_cast<size_t>(index_count), avail) : avail;
        md.indices.resize(cnt);
        const uint8_t* src = st.index_bytes.data() + start * isz;
        for (size_t i = 0; i < cnt; ++i) {
            uint32_t idx = 0;
            if (isz == 2u) {
                uint16_t v16 = 0;
                std::memcpy(&v16, src + i * 2u, 2u);
                idx = static_cast<uint32_t>(v16);
            } else {
                std::memcpy(&idx, src + i * 4u, 4u);
            }
            const int64_t shifted = static_cast<int64_t>(idx) + static_cast<int64_t>(base_vertex);
            md.indices[i] = (shifted >= 0) ? static_cast<uint32_t>(shifted) : 0u;
        }
    };
    auto mesh_clear = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* m = self->find_native(extract_native_ptr(h, argv[0]))) {
                auto& md = self->meshes_[m];
                md.positions.clear();
                md.uvs.clear();
                md.colors.clear();
                md.indices.clear();
                mesh_buf_states().erase(m);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_set_vertex_buffer_params = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                            const proscenia_value_t* argv, proscenia_value_t*,
                                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
        const auto* m = self->find_native(extract_native_ptr(h, argv[0]));
        if (!m) return PROSCENIA_SCRIPT_OK;
        const int32_t vc = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        const void* raw = nullptr;
        size_t len = 0;
        size_t esz = 16u;
        if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            const auto* span = static_cast<const ManagedSpanWrapper*>(argv[2].as.ptr);
            raw = span->begin;
            len = (span->length > 0) ? static_cast<size_t>(span->length) : 0u;
        } else if (argv[2].kind == PROSCENIA_VAL_OBJECT && argv[2].as.obj != PROSCENIA_VM_HANDLE_NULL &&
                   h && h->vtable->get_array_data) {
            if (h->vtable->get_array_data(h, argv[2].as.obj, &raw, &len, &esz) !=
                PROSCENIA_SCRIPT_OK) {
                raw = nullptr;
                len = 0;
            }
        }
        auto& st = mesh_buf_states()[m];
        st.vertex_count = std::max<int32_t>(0, vc);
        st.attrs.clear();
        for (int s = 0; s < 4; ++s) {
            st.stream_strides[s] = 0u;
            st.stream_bytes[s].clear();
        }
        if (raw && len > 0 && esz >= 16u) {
            struct RawVertexAttrDesc {
                int32_t attribute;
                int32_t format;
                int32_t dimension;
                int32_t stream;
            };
            const auto* bytes = static_cast<const uint8_t*>(raw);
            for (size_t i = 0; i < len; ++i) {
                RawVertexAttrDesc d{};
                std::memcpy(&d, bytes + i * esz, sizeof(d));
                const int32_t s = std::clamp<int32_t>(d.stream, 0, 3);
                MeshBufferAttr a{};
                a.attribute = d.attribute;
                a.format = d.format;
                a.dimension = d.dimension;
                a.stream = s;
                a.offset = st.stream_strides[s];
                st.stream_strides[s] +=
                    attr_component_size(d.format) * static_cast<uint32_t>(std::max<int32_t>(0, d.dimension));
                st.attrs.push_back(a);
            }
            for (int s = 0; s < 4; ++s) {
                if (st.stream_strides[s] > 0u && st.vertex_count > 0) {
                    st.stream_bytes[s].assign(
                        static_cast<size_t>(st.vertex_count) * st.stream_strides[s], 0u);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_set_vertex_buffer_data = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t*,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        // InternalSetVertexBufferData[_Injected](self, int stream, IntPtr/Array data,
        //   int dataStart, int meshBufferStart, int count, int elemSize, MeshUpdateFlags flags)
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 7) return PROSCENIA_SCRIPT_OK;
        const auto* m = self->find_native(extract_native_ptr(h, argv[0]));
        if (!m) return PROSCENIA_SCRIPT_OK;
        const int32_t stream = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        if (stream < 0 || stream >= 4) return PROSCENIA_SCRIPT_OK;
        const void* raw = nullptr;
        size_t arr_bytes = SIZE_MAX;
        if (argv[2].kind == PROSCENIA_VAL_PTR) {
            raw = argv[2].as.ptr;
        } else if (argv[2].kind == PROSCENIA_VAL_OBJECT && argv[2].as.obj != PROSCENIA_VM_HANDLE_NULL &&
                   h && h->vtable->get_array_data) {
            size_t alen = 0, aesz = 0;
            if (h->vtable->get_array_data(h, argv[2].as.obj, &raw, &alen, &aesz) ==
                PROSCENIA_SCRIPT_OK) {
                arr_bytes = alen * aesz;
            }
        }
        const int32_t data_start = (argv[3].kind == PROSCENIA_VAL_I32) ? argv[3].as.i32 : 0;
        const int32_t mesh_start = (argv[4].kind == PROSCENIA_VAL_I32) ? argv[4].as.i32 : 0;
        const int32_t count = (argv[5].kind == PROSCENIA_VAL_I32) ? argv[5].as.i32 : 0;
        const int32_t elem_size = (argv[6].kind == PROSCENIA_VAL_I32) ? argv[6].as.i32 : 0;
        if (!raw || data_start < 0 || mesh_start < 0 || count <= 0 || elem_size <= 0) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto it = mesh_buf_states().find(m);
        if (it == mesh_buf_states().end()) return PROSCENIA_SCRIPT_OK;
        auto& st = it->second;
        const size_t src_off = static_cast<size_t>(data_start) * static_cast<size_t>(elem_size);
        const size_t dst_off = static_cast<size_t>(mesh_start) * static_cast<size_t>(elem_size);
        const size_t copy_bytes = static_cast<size_t>(count) * static_cast<size_t>(elem_size);
        if (arr_bytes != SIZE_MAX && (src_off > arr_bytes || copy_bytes > arr_bytes - src_off)) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto& buf = st.stream_bytes[stream];
        if (dst_off + copy_bytes > buf.size()) {
            buf.resize(dst_off + copy_bytes, 0u);
        }
        std::memcpy(buf.data() + dst_off, static_cast<const uint8_t*>(raw) + src_off, copy_bytes);
        unpack_mesh_stream_to_data(st, stream, self->meshes_[m]);
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_set_index_buffer_params = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                           const proscenia_value_t* argv, proscenia_value_t*,
                                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
        const auto* m = self->find_native(extract_native_ptr(h, argv[0]));
        if (!m) return PROSCENIA_SCRIPT_OK;
        const int32_t ic = (argv[1].kind == PROSCENIA_VAL_I32) ? std::max<int32_t>(0, argv[1].as.i32) : 0;
        const int32_t fmt = (argv[2].kind == PROSCENIA_VAL_I32) ? argv[2].as.i32 : 0;
        auto& st = mesh_buf_states()[m];
        st.index_count = ic;
        st.index_format = (fmt == 1) ? 1 : 0;
        const size_t isz = (st.index_format == 1) ? 4u : 2u;
        st.index_bytes.assign(static_cast<size_t>(ic) * isz, 0u);
        self->meshes_[m].indices.clear();
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_set_index_buffer_data = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                         const proscenia_value_t* argv, proscenia_value_t*,
                                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        // InternalSetIndexBufferData[_Injected](self, IntPtr/Array data,
        //   int dataStart, int meshBufferStart, int count, int elemSize, MeshUpdateFlags flags)
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 6) return PROSCENIA_SCRIPT_OK;
        const auto* m = self->find_native(extract_native_ptr(h, argv[0]));
        if (!m) return PROSCENIA_SCRIPT_OK;
        const void* raw = nullptr;
        size_t arr_bytes = SIZE_MAX;
        if (argv[1].kind == PROSCENIA_VAL_PTR) {
            raw = argv[1].as.ptr;
        } else if (argv[1].kind == PROSCENIA_VAL_OBJECT && argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL &&
                   h && h->vtable->get_array_data) {
            size_t alen = 0, aesz = 0;
            if (h->vtable->get_array_data(h, argv[1].as.obj, &raw, &alen, &aesz) ==
                PROSCENIA_SCRIPT_OK) {
                arr_bytes = alen * aesz;
            }
        }
        const int32_t data_start = (argv[2].kind == PROSCENIA_VAL_I32) ? argv[2].as.i32 : 0;
        const int32_t mesh_start = (argv[3].kind == PROSCENIA_VAL_I32) ? argv[3].as.i32 : 0;
        const int32_t count = (argv[4].kind == PROSCENIA_VAL_I32) ? argv[4].as.i32 : 0;
        const int32_t elem_size = (argv[5].kind == PROSCENIA_VAL_I32) ? argv[5].as.i32 : 0;
        if (!raw || data_start < 0 || mesh_start < 0 || count <= 0 || elem_size <= 0) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto& st = mesh_buf_states()[m];
        const size_t src_off = static_cast<size_t>(data_start) * static_cast<size_t>(elem_size);
        const size_t dst_off = static_cast<size_t>(mesh_start) * static_cast<size_t>(elem_size);
        const size_t copy_bytes = static_cast<size_t>(count) * static_cast<size_t>(elem_size);
        if (arr_bytes != SIZE_MAX && (src_off > arr_bytes || copy_bytes > arr_bytes - src_off)) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (dst_off + copy_bytes > st.index_bytes.size()) {
            st.index_bytes.resize(dst_off + copy_bytes, 0u);
        }
        std::memcpy(st.index_bytes.data() + dst_off, static_cast<const uint8_t*>(raw) + src_off,
                    copy_bytes);
        unpack_mesh_indices_to_data(st, self->meshes_[m], 0, st.index_count, 0);
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_set_submesh = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 3 || argv[2].kind != PROSCENIA_VAL_PTR || !argv[2].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* m = self->find_native(extract_native_ptr(h, argv[0]));
        const int32_t sub_idx = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        if (!m || sub_idx != 0) return PROSCENIA_SCRIPT_OK;
        auto it = mesh_buf_states().find(m);
        if (it == mesh_buf_states().end() || it->second.index_bytes.empty()) {
            return PROSCENIA_SCRIPT_OK;
        }
        // Public UnityEngine.Rendering.SubMeshDescriptor layout (48 bytes):
        //   Bounds(24B), MeshTopology(4B), indexStart(4B), indexCount(4B),
        //   baseVertex(4B), firstVertex(4B), vertexCount(4B).
        struct SubMeshDescRaw {
            float bounds[6];
            int32_t topology;
            int32_t index_start;
            int32_t index_count;
            int32_t base_vertex;
            int32_t first_vertex;
            int32_t vertex_count;
        };
        SubMeshDescRaw d{};
        std::memcpy(&d, argv[2].as.ptr, sizeof(d));
        if (d.index_count > 0) {
            unpack_mesh_indices_to_data(it->second, self->meshes_[m], d.index_start, d.index_count,
                                        d.base_vertex);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_has_vertex_attr = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        bool has = false;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            const auto* m = self->find_native(extract_native_ptr(h, argv[0]));
            const int32_t attr = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : -1;
            if (m) {
                if (const auto* md = self->get_mesh_data(m)) {
                    if (attr == 0 && !md->positions.empty()) has = true;
                    else if (attr == 3 && !md->colors.empty()) has = true;
                    else if (attr == 4 && !md->uvs.empty()) has = true;
                }
                if (!has) {
                    if (auto it = mesh_buf_states().find(m); it != mesh_buf_states().end()) {
                        for (const auto& a : it->second.attrs) {
                            if (a.attribute == attr) {
                                has = true;
                                break;
                            }
                        }
                    }
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = has ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_get_index_format = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t fmt = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* m = self->find_native(extract_native_ptr(h, argv[0]))) {
                if (auto it = mesh_buf_states().find(m); it != mesh_buf_states().end()) {
                    fmt = it->second.index_format;
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = fmt;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_set_index_format = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* m = self->find_native(extract_native_ptr(h, argv[0]))) {
                mesh_buf_states()[m].index_format =
                    (argv[1].kind == PROSCENIA_VAL_I32 && argv[1].as.i32 == 1) ? 1 : 0;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_set_channel = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->get_array_data || argc < 5 ||
            argv[4].kind != PROSCENIA_VAL_OBJECT ||
            argv[4].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* m = self->find_native(extract_native_ptr(h, argv[0]));
        if (!m) return PROSCENIA_SCRIPT_OK;
        const int32_t channel = argv[1].as.i32;
        const int32_t fmt = argv[2].as.i32;
        const int32_t dim = argv[3].as.i32;
        const void* raw = nullptr;
        size_t len = 0, esz = 0;
        if (h->vtable->get_array_data(h, argv[4].as.obj, &raw, &len, &esz) != PROSCENIA_SCRIPT_OK ||
            !raw || len == 0) {
            return PROSCENIA_SCRIPT_OK;
        }
        size_t start = 0;
        size_t count = len;
        if (argc == 6 && argv[5].kind == PROSCENIA_VAL_I32) {
            if (argv[5].as.i32 >= 0) count = std::min(len, static_cast<size_t>(argv[5].as.i32));
        } else if (argc >= 8 && argv[6].kind == PROSCENIA_VAL_I32 &&
                   argv[7].kind == PROSCENIA_VAL_I32) {
            if (argv[6].as.i32 > 0) start = static_cast<size_t>(argv[6].as.i32);
            if (argv[7].as.i32 >= 0) count = static_cast<size_t>(argv[7].as.i32);
            if (start > len) return PROSCENIA_SCRIPT_OK;
            if (count > len - start) count = len - start;
        }
        auto& md = self->meshes_[m];
        const auto* bytes = static_cast<const uint8_t*>(raw) + start * esz;
        // Unity 2018.x uses InternalShaderChannel (Color=2, TexCoord0=3) with the 5-param
        // SetArrayForChannelImpl (argc==6), whereas Unity 2019.3+ uses VertexAttribute
        // (Tangent=2, Color=3, TexCoord0=4).
        const bool legacy_channel_enum = (argc == 6);
        if (channel == 0 && fmt == 0 && dim == 3 && esz == sizeof(Vec3)) {
            md.positions.resize(count);
            std::memcpy(md.positions.data(), bytes, count * sizeof(Vec3));
        } else if ((legacy_channel_enum ? channel == 3 : channel == 4) && fmt == 0 && dim == 2 &&
                   esz == sizeof(Vec2)) {
            md.uvs.resize(count);
            std::memcpy(md.uvs.data(), bytes, count * sizeof(Vec2));
        } else if ((legacy_channel_enum ? channel == 2 : channel == 3) && fmt == 0 && dim == 4 &&
                   esz == sizeof(Color)) {
            md.colors.resize(count);
            std::memcpy(md.colors.data(), bytes, count * sizeof(Color));
        } else if ((legacy_channel_enum ? channel == 2 : channel == 3) && fmt == 2 && dim == 4 &&
                   esz == 4u) {
            md.colors.resize(count);
            for (size_t i = 0; i < count; ++i) {
                md.colors[i] = Color{static_cast<float>(bytes[i * 4 + 0]) / 255.0f,
                                     static_cast<float>(bytes[i * 4 + 1]) / 255.0f,
                                     static_cast<float>(bytes[i * 4 + 2]) / 255.0f,
                                     static_cast<float>(bytes[i * 4 + 3]) / 255.0f};
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto noalloc_extract_array = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!out_res || !h || !h->vtable || !h->vtable->get_field_ptr || argc < 1 ||
            argv[0].kind != PROSCENIA_VAL_OBJECT || argv[0].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        void* items_raw = nullptr;
        if (h->vtable->get_field_ptr(h, argv[0].as.obj, "_items", &items_raw) ==
                PROSCENIA_SCRIPT_OK &&
            items_raw) {
            out_res->as.obj =
                static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(items_raw));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_get_channel = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->get_array_data || argc < 5 ||
            argv[4].kind != PROSCENIA_VAL_OBJECT ||
            argv[4].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* m = self->find_native(extract_native_ptr(h, argv[0]));
        const auto* md = m ? self->get_mesh_data(m) : nullptr;
        if (!md) return PROSCENIA_SCRIPT_OK;
        const int32_t channel = argv[1].as.i32;
        const int32_t fmt = argv[2].as.i32;
        const int32_t dim = argv[3].as.i32;
        const void* raw = nullptr;
        size_t len = 0, esz = 0;
        if (h->vtable->get_array_data(h, argv[4].as.obj, &raw, &len, &esz) != PROSCENIA_SCRIPT_OK ||
            !raw || len == 0) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* dst = const_cast<uint8_t*>(static_cast<const uint8_t*>(raw));
        if (channel == 0 && fmt == 0 && dim == 3 && esz == sizeof(Vec3)) {
            const size_t n = std::min(len, md->positions.size());
            if (n > 0) std::memcpy(dst, md->positions.data(), n * sizeof(Vec3));
        } else if (channel == 4 && fmt == 0 && dim == 2 && esz == sizeof(Vec2)) {
            const size_t n = std::min(len, md->uvs.size());
            if (n > 0) std::memcpy(dst, md->uvs.data(), n * sizeof(Vec2));
        } else if (channel == 3 && fmt == 0 && dim == 4 && esz == sizeof(Color)) {
            const size_t n = std::min(len, md->colors.size());
            if (n > 0) std::memcpy(dst, md->colors.data(), n * sizeof(Color));
        } else if (channel == 3 && fmt == 2 && dim == 4 && esz == 4u) {
            const size_t n = std::min(len, md->colors.size());
            for (size_t i = 0; i < n; ++i) {
                dst[i * 4u + 0u] = static_cast<uint8_t>(std::clamp(md->colors[i].r, 0.0f, 1.0f) * 255.0f + 0.5f);
                dst[i * 4u + 1u] = static_cast<uint8_t>(std::clamp(md->colors[i].g, 0.0f, 1.0f) * 255.0f + 0.5f);
                dst[i * 4u + 2u] = static_cast<uint8_t>(std::clamp(md->colors[i].b, 0.0f, 1.0f) * 255.0f + 0.5f);
                dst[i * 4u + 3u] = static_cast<uint8_t>(std::clamp(md->colors[i].a, 0.0f, 1.0f) * 255.0f + 0.5f);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_set_indices = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->get_array_data || argc < 4) {
            return PROSCENIA_SCRIPT_OK;
        }
        // Unity 6 passes (self, submesh, topology, dims/flags, array, start, count);
        // Unity 2018.x passes (self, submesh, topology, array, calculateBounds, baseVertex).
        uint32_t arr_idx = 4u;
        if (argc >= 5 && argv[4].kind == PROSCENIA_VAL_OBJECT &&
            argv[4].as.obj != PROSCENIA_VM_HANDLE_NULL) {
            arr_idx = 4u;
        } else if (argv[3].kind == PROSCENIA_VAL_OBJECT &&
                   argv[3].as.obj != PROSCENIA_VM_HANDLE_NULL) {
            arr_idx = 3u;
        } else {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* m = self->find_native(extract_native_ptr(h, argv[0]));
        if (!m) return PROSCENIA_SCRIPT_OK;
        const void* raw = nullptr;
        size_t len = 0, esz = 0;
        if (h->vtable->get_array_data(h, argv[arr_idx].as.obj, &raw, &len, &esz) !=
                PROSCENIA_SCRIPT_OK ||
            !raw) {
            return PROSCENIA_SCRIPT_OK;
        }
        size_t start = 0;
        size_t count = len;
        if (arr_idx == 4u && argc >= 7 && argv[5].kind == PROSCENIA_VAL_I32 &&
            argv[6].kind == PROSCENIA_VAL_I32) {
            if (argv[5].as.i32 > 0) start = static_cast<size_t>(argv[5].as.i32);
            if (argv[6].as.i32 >= 0) count = static_cast<size_t>(argv[6].as.i32);
            if (start > len) return PROSCENIA_SCRIPT_OK;
            if (count > len - start) count = len - start;
        }
        auto& md = self->meshes_[m];
        const auto* bytes = static_cast<const uint8_t*>(raw) + start * esz;
        md.indices.resize(count);
        if (esz == 2u) {
            const auto* s16 = reinterpret_cast<const uint16_t*>(bytes);
            for (size_t i = 0; i < count; ++i) md.indices[i] = static_cast<uint32_t>(s16[i]);
        } else if (esz == 4u) {
            std::memcpy(md.indices.data(), bytes, count * sizeof(uint32_t));
        } else {
            md.indices.clear();
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_get_vcount = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t vc = 0;
        if (self && argc >= 1) {
            if (const auto* md = self->get_mesh_data(self->find_native(extract_native_ptr(h, argv[0])))) {
                vc = static_cast<int32_t>(md->positions.size());
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = vc;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_get_icount = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t ic = 0;
        if (self && argc >= 1) {
            if (const auto* md = self->get_mesh_data(self->find_native(extract_native_ptr(h, argv[0])))) {
                ic = static_cast<int32_t>(md->indices.size());
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = ic;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mf_set_mesh = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* mf = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                mf->mesh_filter_mesh = self->find_native_mut(extract_native_ptr(h, argv[1]));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mf_get_mesh_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !out_res || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* mf = self->find_native_mut(extract_native_ptr(h, argv[0]));
        const auto* m = mf ? mf->mesh_filter_mesh : nullptr;
        if (!m && mf && self->cls_mesh_ != PROSCENIA_VM_HANDLE_NULL && h->vtable->create_object) {
            proscenia_vm_object_t mobj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object(h, self->cls_mesh_, &mobj, out_err) == PROSCENIA_SCRIPT_OK &&
                mobj != PROSCENIA_VM_HANDLE_NULL) {
                auto* mnat = self->attach_native(h, mobj, 43, "RuntimeMesh");
                mf->mesh_filter_mesh = mnat;
                m = mnat;
            }
        }
        if (m && m->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, m->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    static auto ensure_unique_mf_mesh = [](UnityObjectBridge* self, proscenia_script_host_t* h,
                                           NativeAssetObject* mf,
                                           proscenia_error_buf_t* out_err) -> const NativeAssetObject* {
        if (!self || !h || !mf) return nullptr;
        NativeAssetObject* m = mf->mesh_filter_mesh;
        if (m && m->file_key.empty()) {
            bool shared = false;
            for (const auto& up : self->objects_) {
                const auto* o = up.get();
                if (o && o != mf && o->class_id == 33 && o->mesh_filter_mesh == m) {
                    shared = true;
                    break;
                }
            }
            if (!shared) return m;
        }
        if (self->cls_mesh_ == PROSCENIA_VM_HANDLE_NULL || !h->vtable->create_object) {
            return m;
        }
        proscenia_vm_object_t mobj = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object(h, self->cls_mesh_, &mobj, out_err) != PROSCENIA_SCRIPT_OK ||
            mobj == PROSCENIA_VM_HANDLE_NULL) {
            return m;
        }
        auto* cloned =
            self->attach_native(h, mobj, 43, m ? (m->name_utf8 + " (Instance)") : "RuntimeMesh");
        if (!cloned) return m;
        if (m) {
            if (auto mit = self->meshes_.find(m); mit != self->meshes_.end()) {
                self->meshes_[cloned] = mit->second;
            }
        }
        mf->mesh_filter_mesh = cloned;
        return cloned;
    };
    auto mf_get_unique_mesh_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !out_res || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* mf = self->find_native_mut(extract_native_ptr(h, argv[0]));
        const auto* m = ensure_unique_mf_mesh(self, h, mf, out_err);
        if (m && m->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            (void)h->vtable->resolve_handle(h, m->gc_handle, &out_res->as.obj);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mf_get_unique_mesh = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && out_res &&
            h->vtable->get_gc_handle_intptr) {
            auto* mf = self->find_native_mut(argv[0].as.ptr);
            const auto* m = ensure_unique_mf_mesh(self, h, mf, out_err);
            if (m && m->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                void* p = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, m->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                    out_res->as.ptr = p;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mf_get_mesh = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && out_res &&
            h->vtable->get_gc_handle_intptr) {
            const auto* mf = self->find_native(argv[0].as.ptr);
            const auto* m = mf ? mf->mesh_filter_mesh : nullptr;
            if (m && m->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                void* p = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, m->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                    out_res->as.ptr = p;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_set_material = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* r = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                auto* mat = self->find_native_mut(extract_native_ptr(h, argv[1]));
                r->renderer_materials.clear();
                if (mat) r->renderer_materials.push_back(mat);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_get_material_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !out_res || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* r = self->find_native_mut(extract_native_ptr(h, argv[0]));
        const auto* mat = self->get_renderer_material(r);
        if (!mat && r && self->cls_material_ != PROSCENIA_VM_HANDLE_NULL && h->vtable->create_object) {
            proscenia_vm_object_t mobj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object(h, self->cls_material_, &mobj, out_err) ==
                    PROSCENIA_SCRIPT_OK &&
                mobj != PROSCENIA_VM_HANDLE_NULL) {
                auto* mnat = self->attach_native(h, mobj, 21, "DefaultMaterial");
                r->renderer_materials.push_back(mnat);
                mat = mnat;
            }
        }
        if (mat && mat->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, mat->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_get_material = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && out_res &&
            h->vtable->get_gc_handle_intptr) {
            const auto* r = self->find_native(argv[0].as.ptr);
            const auto* mat = self->get_renderer_material(r);
            if (mat && mat->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                void* p = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, mat->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                    out_res->as.ptr = p;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_set_material_array = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->get_array_data || !h->vtable->get_field_ptr || argc < 2 ||
            argv[1].kind != PROSCENIA_VAL_OBJECT ||
            argv[1].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* r = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!r) return PROSCENIA_SCRIPT_OK;
        const void* raw = nullptr;
        size_t len = 0, esz = 0;
        if (h->vtable->get_array_data(h, argv[1].as.obj, &raw, &len, &esz) != PROSCENIA_SCRIPT_OK ||
            !raw || esz != sizeof(void*)) {
            return PROSCENIA_SCRIPT_OK;
        }
        r->renderer_materials.clear();
        const auto* ptrs = static_cast<void* const*>(raw);
        for (size_t i = 0; i < len; ++i) {
            if (!ptrs[i]) {
                r->renderer_materials.push_back(nullptr);
                continue;
            }
            void* cached = nullptr;
            if (h->vtable->get_field_ptr(
                    h, static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(ptrs[i])),
                    "m_CachedPtr", &cached) == PROSCENIA_SCRIPT_OK &&
                cached) {
                r->renderer_materials.push_back(self->find_native_mut(cached));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_get_material_array = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->create_object_array || !h->vtable->resolve_handle ||
            argc < 1 || !out_res) {
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_OBJECT;
                out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        std::vector<proscenia_vm_object_t> items;
        if (const auto* r = self->find_native(extract_native_ptr(h, argv[0]))) {
            for (const auto* mat : r->renderer_materials) {
                proscenia_vm_object_t mo = PROSCENIA_VM_HANDLE_NULL;
                if (mat && mat->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                    (void)h->vtable->resolve_handle(h, mat->gc_handle, &mo);
                }
                items.push_back(mo);
            }
        }
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        (void)h->vtable->create_object_array(h, self->cls_material_,
                                             items.empty() ? nullptr : items.data(), items.size(),
                                             &arr, out_err);
        out_res->kind = PROSCENIA_VAL_OBJECT;
        out_res->as.obj = arr;
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_set_mpb = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2) return PROSCENIA_SCRIPT_OK;
        const auto* r = self->find_native(extract_native_ptr(h, argv[0]));
        if (!r) return PROSCENIA_SCRIPT_OK;
        if (void* mp = uwr_extract_ptr(h, argv[1])) {
            self->renderer_mpbs_[r] = *static_cast<const NativePropBlock*>(mp);
        } else {
            self->renderer_mpbs_.erase(r);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rend_get_mpb = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* r = self->find_native(extract_native_ptr(h, argv[0]));
        void* mp = uwr_extract_ptr(h, argv[1]);
        if (!mp) return PROSCENIA_SCRIPT_OK;
        auto* dst = static_cast<NativePropBlock*>(mp);
        if (r) {
            if (auto it = self->renderer_mpbs_.find(r); it != self->renderer_mpbs_.end()) {
                *dst = it->second;
                return PROSCENIA_SCRIPT_OK;
            }
        }
        dst->floats.clear();
        dst->ints.clear();
        dst->colors.clear();
        dst->textures.clear();
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_internal_create = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t*,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_OBJECT &&
            argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL) {
            (void)self->attach_native(h, argv[0].as.obj, 43, "Mesh");
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_f32 = [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
                          proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        (void)ud; (void)argc; (void)argv;
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_depth = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->cam_depth = argv[1].as.f32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_depth = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = n ? n->cam_depth : 0.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_ortho = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->cam_ortho = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_ortho = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (n && n->cam_ortho) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_ortho_sz = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->cam_ortho_size = argv[1].as.f32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_ortho_sz = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = n ? n->cam_ortho_size : 5.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_fov = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->cam_fov = argv[1].as.f32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_fov = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = n ? n->cam_fov : 60.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_near = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->cam_near = argv[1].as.f32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_near = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = n ? n->cam_near : 0.3f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_far = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->cam_far = argv[1].as.f32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_far = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = n ? n->cam_far : 1000.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_culling = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->cam_culling_mask = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_culling = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = n ? n->cam_culling_mask : -1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_clear = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->cam_clear_flags = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_clear = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = n ? n->cam_clear_flags : 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_bg = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                    std::memcpy(&n->cam_bg_color, argv[1].as.ptr, sizeof(Color));
                } else if (argv[1].kind == PROSCENIA_VAL_VEC4) {
                    n->cam_bg_color = Color{argv[1].as.v4.x, argv[1].as.v4.y, argv[1].as.v4.z,
                                            argv[1].as.v4.w};
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_bg = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t* out_res,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const Color c = n ? n->cam_bg_color : Color{0.192f, 0.302f, 0.475f, 0.0f};
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &c, sizeof(Color));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC4;
            out_res->as.v4 = {c.r, c.g, c.b, c.a};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_aspect = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                         proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const float w = static_cast<float>(self ? self->screen_width_ : 1280);
        const float h = static_cast<float>(self && self->screen_height_ > 0 ? self->screen_height_
                                                                            : 720);
        if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = w / h; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_rect = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const Rect r = n ? n->cam_rect : Rect{0.0f, 0.0f, 1.0f, 1.0f};
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &r, sizeof(Rect));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC4;
            out_res->as.v4 = {r.x, r.y, r.width, r.height};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_rect = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                    std::memcpy(&n->cam_rect, argv[1].as.ptr, sizeof(Rect));
                } else if (argv[1].kind == PROSCENIA_VAL_VEC4) {
                    n->cam_rect = Rect{argv[1].as.v4.x, argv[1].as.v4.y, argv[1].as.v4.z,
                                       argv[1].as.v4.w};
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_lens_shift = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const Vec2 v = n ? n->cam_lens_shift : Vec2{0.0f, 0.0f};
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &v, sizeof(Vec2));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC2;
            out_res->as.v2 = {v.x, v.y};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_set_lens_shift = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                    std::memcpy(&n->cam_lens_shift, argv[1].as.ptr, sizeof(Vec2));
                } else if (argv[1].kind == PROSCENIA_VAL_VEC2) {
                    n->cam_lens_shift = Vec2{argv[1].as.v2.x, argv[1].as.v2.y};
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_gate_fit = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                               proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 2; // Camera.GateFitMode.Horizontal
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_focus_dist = [](void*, proscenia_script_host_t*, uint32_t,
                                 const proscenia_value_t*, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = 10.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_sensor_size = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        const Vec2 v{36.0f, 24.0f};
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &v, sizeof(Vec2));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC2;
            out_res->as.v2 = {v.x, v.y};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_focal_len = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = 50.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_iso = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                          proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 200;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_shutter = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = 0.005f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_aperture = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                               proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = 16.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_blade_count = [](void*, proscenia_script_host_t*, uint32_t,
                                  const proscenia_value_t*, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 5;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_curvature = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        const Vec2 v{2.0f, 11.0f};
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &v, sizeof(Vec2));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC2;
            out_res->as.v2 = {v.x, v.y};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_barrel_clip = [](void*, proscenia_script_host_t*, uint32_t,
                                  const proscenia_value_t*, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = 0.25f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_is_compressed_tex_fmt = [](void*, proscenia_script_host_t*, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        const int32_t fmt = (argc >= 1) ? argv[0].as.i32 : 0;
        bool compressed = false;
        switch (fmt) {
        case 10: case 12: case 24: case 25: case 26: case 27: case 28: case 29:
        case 30: case 31: case 32: case 33: case 34: case 45: case 46: case 47:
        case 48: case 49: case 50: case 51: case 52: case 53: case 54: case 55:
        case 56: case 57: case 58: case 59: case 60: case 64: case 65:
            compressed = true;
            break;
        default:
            break;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = compressed ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct RawTexHelper {
        static void upload(NativeAssetObject* nat, const uint8_t* src, size_t src_len) {
            if (!nat || !src || src_len == 0u || nat->rt_width <= 0 || nat->rt_height <= 0) return;
            const size_t px_count =
                static_cast<size_t>(nat->rt_width) * static_cast<size_t>(nat->rt_height);
            constexpr size_t kMaxPx = 16384u * 16384u;
            if (px_count == 0u || px_count > kMaxPx) return;
            nat->runtime_rgba.assign(px_count * 4u, 255u);
            uint8_t* dst = nat->runtime_rgba.data();
            const int32_t fmt = nat->tex_unity_format;
            if (fmt == 5) { // ARGB32 -> RGBA8
                const size_t n = std::min(px_count, src_len / 4u);
                for (size_t i = 0; i < n; ++i) {
                    dst[i * 4u + 0u] = src[i * 4u + 1u];
                    dst[i * 4u + 1u] = src[i * 4u + 2u];
                    dst[i * 4u + 2u] = src[i * 4u + 3u];
                    dst[i * 4u + 3u] = src[i * 4u + 0u];
                }
            } else if (fmt == 14) { // BGRA32 -> RGBA8
                const size_t n = std::min(px_count, src_len / 4u);
                for (size_t i = 0; i < n; ++i) {
                    dst[i * 4u + 0u] = src[i * 4u + 2u];
                    dst[i * 4u + 1u] = src[i * 4u + 1u];
                    dst[i * 4u + 2u] = src[i * 4u + 0u];
                    dst[i * 4u + 3u] = src[i * 4u + 3u];
                }
            } else if (fmt == 3) { // RGB24 -> RGBA8
                const size_t n = std::min(px_count, src_len / 3u);
                for (size_t i = 0; i < n; ++i) {
                    dst[i * 4u + 0u] = src[i * 3u + 0u];
                    dst[i * 4u + 1u] = src[i * 3u + 1u];
                    dst[i * 4u + 2u] = src[i * 3u + 2u];
                    dst[i * 4u + 3u] = 255u;
                }
            } else if (fmt == 1) { // Alpha8 -> RGBA8
                const size_t n = std::min(px_count, src_len);
                for (size_t i = 0; i < n; ++i) {
                    dst[i * 4u + 0u] = 255u;
                    dst[i * 4u + 1u] = 255u;
                    dst[i * 4u + 2u] = 255u;
                    dst[i * 4u + 3u] = src[i];
                }
            } else { // RGBA32 / default
                const size_t n = std::min(px_count * 4u, src_len);
                std::memcpy(dst, src, n);
            }
            nat->runtime_rgba_bottom_up = true;
            nat->runtime_rgb24 = false;
            ++nat->runtime_tex_gen;
        }
    };
    auto tex2d_load_raw_array = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool ok = false;
        if (self && h && argc >= 2 && argv[1].kind == PROSCENIA_VAL_OBJECT &&
            argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_array_data) {
            auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]));
            const void* raw = nullptr;
            size_t len = 0u, elem_sz = 0u;
            if (h->vtable->get_array_data(h, argv[1].as.obj, &raw, &len, &elem_sz) ==
                    PROSCENIA_SCRIPT_OK &&
                raw && len > 0u && elem_sz > 0u) {
                RawTexHelper::upload(nat, static_cast<const uint8_t*>(raw), len * elem_sz);
                ok = true;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = ok ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tex2d_load_raw_ptr = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool ok = false;
        if (self && h && argc >= 3 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]));
            const size_t nbytes = static_cast<size_t>(argv[2].as.u64);
            RawTexHelper::upload(nat, static_cast<const uint8_t*>(argv[1].as.ptr), nbytes);
            ok = true;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = ok ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_pixel_rect = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const float sw = static_cast<float>((self && self->screen_width_ > 0) ? self->screen_width_ : 1280);
        const float sh = static_cast<float>((self && self->screen_height_ > 0) ? self->screen_height_ : 720);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const Rect r = n ? n->cam_rect : Rect{0.0f, 0.0f, 1.0f, 1.0f};
        const Rect pr{r.x * sw, r.y * sh, r.width * sw, r.height * sh};
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &pr, sizeof(Rect));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC4;
            out_res->as.v4 = {pr.x, pr.y, pr.width, pr.height};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_pixel_w = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const float sw = static_cast<float>((self && self->screen_width_ > 0) ? self->screen_width_ : 1280);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const Rect r = n ? n->cam_rect : Rect{0.0f, 0.0f, 1.0f, 1.0f};
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = static_cast<int32_t>(std::lround(r.width * sw));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_pixel_h = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const float sh = static_cast<float>((self && self->screen_height_ > 0) ? self->screen_height_ : 720);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const Rect r = n ? n->cam_rect : Rect{0.0f, 0.0f, 1.0f, 1.0f};
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = static_cast<int32_t>(std::lround(r.height * sh));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct CameraRayOps {
        static Quat q_norm(const Quat& q) noexcept {
            const float len = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
            if (len <= 1e-6f) return Quat::identity();
            const float inv = 1.0f / len;
            return {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
        }
        static Quat q_mul(const Quat& a, const Quat& b) noexcept {
            return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
                    a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                    a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
                    a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
        }
        static Vec3 q_rot(const Quat& q, const Vec3& v) noexcept {
            const float tx = 2.0f * (q.y * v.z - q.z * v.y);
            const float ty = 2.0f * (q.z * v.x - q.x * v.z);
            const float tz = 2.0f * (q.x * v.y - q.y * v.x);
            return {v.x + q.w * tx + (q.y * tz - q.z * ty),
                    v.y + q.w * ty + (q.z * tx - q.x * tz),
                    v.z + q.w * tz + (q.x * ty - q.y * tx)};
        }
        struct Frame {
            float pw = 1280.0f;
            float ph = 720.0f;
            Rect rect{0.0f, 0.0f, 1.0f, 1.0f};
            float rw = 1.0f;
            float rh = 1.0f;
            float aspect = 1280.0f / 720.0f;
            Vec3 pos = Vec3::zero();
            Vec3 right{1.0f, 0.0f, 0.0f};
            Vec3 up{0.0f, 1.0f, 0.0f};
            Vec3 fwd{0.0f, 0.0f, 1.0f};
        };
        static Frame compute(const UnityObjectBridge* self, const NativeAssetObject* cam) noexcept {
            Frame f{};
            if (cam && cam->cam_target_texture && cam->cam_target_texture->rt_width > 0 &&
                cam->cam_target_texture->rt_height > 0) {
                f.pw = static_cast<float>(cam->cam_target_texture->rt_width);
                f.ph = static_cast<float>(cam->cam_target_texture->rt_height);
            } else {
                f.pw = static_cast<float>((self && self->screen_width_ > 0) ? self->screen_width_
                                                                            : 1280);
                f.ph = static_cast<float>((self && self->screen_height_ > 0) ? self->screen_height_
                                                                             : 720);
            }
            f.rect = cam ? cam->cam_rect : Rect{0.0f, 0.0f, 1.0f, 1.0f};
            f.rw = (f.rect.width > 1e-6f) ? f.rect.width : 1.0f;
            f.rh = (f.rect.height > 1e-6f) ? f.rect.height : 1.0f;
            f.aspect = (f.rh * f.ph > 1e-4f) ? ((f.rw * f.pw) / (f.rh * f.ph)) : (f.pw / f.ph);
            if (cam && cam->owner_go) {
                const Mat4d w = compute_world_mat4d(cam->owner_go);
                f.pos = Vec3{static_cast<float>(w.m[12]), static_cast<float>(w.m[13]),
                             static_cast<float>(w.m[14])};
                const NativeAssetObject* chain[64]{};
                int n = 0;
                for (const auto* tr = cam->owner_go->transform; tr && n < 64; tr = tr->parent) {
                    chain[n++] = tr;
                }
                Quat qw = Quat::identity();
                for (int i = n - 1; i >= 0; --i) {
                    qw = q_norm(q_mul(qw, q_norm(chain[i]->local_rotation)));
                }
                f.right = q_rot(qw, Vec3{1.0f, 0.0f, 0.0f});
                f.up = q_rot(qw, Vec3{0.0f, 1.0f, 0.0f});
                f.fwd = q_rot(qw, Vec3{0.0f, 0.0f, 1.0f});
            }
            return f;
        }
        static void viewport_to_ray(const Frame& f, const NativeAssetObject* cam, float vx,
                                    float vy, float out_ray[6]) noexcept {
            const float ndc_x = (vx - 0.5f) * 2.0f;
            const float ndc_y = (vy - 0.5f) * 2.0f;
            Vec3 origin = f.pos;
            Vec3 dir = f.fwd;
            if (cam && cam->cam_ortho) {
                const float half_h = (cam->cam_ortho_size > 1e-4f) ? cam->cam_ortho_size : 5.0f;
                const float half_w = std::max(1e-4f, half_h * f.aspect);
                const float near_c = cam->cam_near;
                origin = Vec3{
                    f.pos.x + f.right.x * (ndc_x * half_w) + f.up.x * (ndc_y * half_h) +
                        f.fwd.x * near_c,
                    f.pos.y + f.right.y * (ndc_x * half_w) + f.up.y * (ndc_y * half_h) +
                        f.fwd.y * near_c,
                    f.pos.z + f.right.z * (ndc_x * half_w) + f.up.z * (ndc_y * half_h) +
                        f.fwd.z * near_c,
                };
                dir = f.fwd;
            } else {
                const float fov_deg = std::clamp(
                    (cam && cam->cam_fov > 1.0f) ? cam->cam_fov : 60.0f, 1.0f, 175.0f);
                const float tan_half = std::tan(fov_deg * (3.14159265358979323846f / 360.0f));
                const float ox = ndc_x * tan_half * f.aspect;
                const float oy = ndc_y * tan_half;
                Vec3 d{f.fwd.x + f.right.x * ox + f.up.x * oy,
                       f.fwd.y + f.right.y * ox + f.up.y * oy,
                       f.fwd.z + f.right.z * ox + f.up.z * oy};
                const float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
                if (len > 1e-6f) {
                    const float inv = 1.0f / len;
                    dir = Vec3{d.x * inv, d.y * inv, d.z * inv};
                }
            }
            out_ray[0] = origin.x;
            out_ray[1] = origin.y;
            out_ray[2] = origin.z;
            out_ray[3] = dir.x;
            out_ray[4] = dir.y;
            out_ray[5] = dir.z;
        }
        static Vec3 world_to_viewport(const Frame& f, const NativeAssetObject* cam,
                                      const Vec3& p) noexcept {
            const Vec3 rel{p.x - f.pos.x, p.y - f.pos.y, p.z - f.pos.z};
            const float lx = rel.x * f.right.x + rel.y * f.right.y + rel.z * f.right.z;
            const float ly = rel.x * f.up.x + rel.y * f.up.y + rel.z * f.up.z;
            const float lz = rel.x * f.fwd.x + rel.y * f.fwd.y + rel.z * f.fwd.z;
            if (!cam || cam->cam_ortho) {
                const float half_h = (cam && cam->cam_ortho_size > 1e-4f) ? cam->cam_ortho_size
                                                                          : 5.0f;
                const float half_w = std::max(1e-4f, half_h * f.aspect);
                return Vec3{0.5f + lx / (2.0f * half_w), 0.5f + ly / (2.0f * half_h), lz};
            }
            const float fov_deg = std::clamp(cam->cam_fov > 1.0f ? cam->cam_fov : 60.0f, 1.0f,
                                             175.0f);
            const float tan_half = std::tan(fov_deg * (3.14159265358979323846f / 360.0f));
            const float denom =
                (std::fabs(lz) > 1e-5f) ? lz : ((lz >= 0.0f) ? 1e-5f : -1e-5f);
            return Vec3{0.5f + lx / (2.0f * denom * tan_half * f.aspect),
                        0.5f + ly / (2.0f * denom * tan_half), lz};
        }
        static Vec3 viewport_to_world(const Frame& f, const NativeAssetObject* cam,
                                      const Vec3& vp) noexcept {
            const float ndc_x = (vp.x - 0.5f) * 2.0f;
            const float ndc_y = (vp.y - 0.5f) * 2.0f;
            float ox = 0.0f;
            float oy = 0.0f;
            if (!cam || cam->cam_ortho) {
                const float half_h = (cam && cam->cam_ortho_size > 1e-4f) ? cam->cam_ortho_size
                                                                          : 5.0f;
                const float half_w = std::max(1e-4f, half_h * f.aspect);
                ox = ndc_x * half_w;
                oy = ndc_y * half_h;
            } else {
                const float fov_deg = std::clamp(cam->cam_fov > 1.0f ? cam->cam_fov : 60.0f, 1.0f,
                                                 175.0f);
                const float tan_half = std::tan(fov_deg * (3.14159265358979323846f / 360.0f));
                ox = ndc_x * vp.z * tan_half * f.aspect;
                oy = ndc_y * vp.z * tan_half;
            }
            return Vec3{f.pos.x + f.right.x * ox + f.up.x * oy + f.fwd.x * vp.z,
                        f.pos.y + f.right.y * ox + f.up.y * oy + f.fwd.y * vp.z,
                        f.pos.z + f.right.z * ox + f.up.z * oy + f.fwd.z * vp.z};
        }
    };
    auto cam_screen_point_to_ray = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        Vec2 p{};
        if (argc >= 2) {
            if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                std::memcpy(&p, argv[1].as.ptr, sizeof(Vec2));
            } else if (argv[1].kind == PROSCENIA_VAL_VEC2) {
                p = Vec2{argv[1].as.v2.x, argv[1].as.v2.y};
            } else if (argv[1].kind == PROSCENIA_VAL_VEC3) {
                p = Vec2{argv[1].as.v3.x, argv[1].as.v3.y};
            }
        }
        const auto f = CameraRayOps::compute(self, n);
        const float vx = (p.x / f.pw - f.rect.x) / f.rw;
        const float vy = (p.y / f.ph - f.rect.y) / f.rh;
        float ray[6]{};
        CameraRayOps::viewport_to_ray(f, n, vx, vy, ray);
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memcpy(argv[3].as.ptr, ray, sizeof(ray));
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, ray, sizeof(ray));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_viewport_point_to_ray = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t*,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        Vec2 vp{};
        if (argc >= 2) {
            if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                std::memcpy(&vp, argv[1].as.ptr, sizeof(Vec2));
            } else if (argv[1].kind == PROSCENIA_VAL_VEC2) {
                vp = Vec2{argv[1].as.v2.x, argv[1].as.v2.y};
            } else if (argv[1].kind == PROSCENIA_VAL_VEC3) {
                vp = Vec2{argv[1].as.v3.x, argv[1].as.v3.y};
            }
        }
        const auto f = CameraRayOps::compute(self, n);
        float ray[6]{};
        CameraRayOps::viewport_to_ray(f, n, vp.x, vp.y, ray);
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memcpy(argv[3].as.ptr, ray, sizeof(ray));
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, ray, sizeof(ray));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_screen_to_viewport = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const auto f = CameraRayOps::compute(self, n);
        Vec3 p = Vec3::zero();
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(&p, argv[1].as.ptr, sizeof(Vec3));
        } else if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_VEC3) {
            p = Vec3{argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
        }
        const Vec3 v{(p.x / f.pw - f.rect.x) / f.rw, (p.y / f.ph - f.rect.y) / f.rh, p.z};
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memcpy(argv[3].as.ptr, &v, sizeof(Vec3));
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, &v, sizeof(Vec3));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC3;
            out_res->as.v3 = {v.x, v.y, v.z};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_viewport_to_screen = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const auto f = CameraRayOps::compute(self, n);
        Vec3 p = Vec3::zero();
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(&p, argv[1].as.ptr, sizeof(Vec3));
        } else if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_VEC3) {
            p = Vec3{argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
        }
        const Vec3 v{(f.rect.x + p.x * f.rect.width) * f.pw,
                     (f.rect.y + p.y * f.rect.height) * f.ph, p.z};
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memcpy(argv[3].as.ptr, &v, sizeof(Vec3));
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, &v, sizeof(Vec3));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC3;
            out_res->as.v3 = {v.x, v.y, v.z};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_world_to_viewport = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const auto f = CameraRayOps::compute(self, n);
        Vec3 p = Vec3::zero();
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(&p, argv[1].as.ptr, sizeof(Vec3));
        } else if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_VEC3) {
            p = Vec3{argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
        }
        const Vec3 v = CameraRayOps::world_to_viewport(f, n, p);
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memcpy(argv[3].as.ptr, &v, sizeof(Vec3));
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, &v, sizeof(Vec3));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC3;
            out_res->as.v3 = {v.x, v.y, v.z};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_world_to_screen = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const auto f = CameraRayOps::compute(self, n);
        Vec3 p = Vec3::zero();
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(&p, argv[1].as.ptr, sizeof(Vec3));
        } else if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_VEC3) {
            p = Vec3{argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
        }
        const Vec3 vp = CameraRayOps::world_to_viewport(f, n, p);
        const Vec3 v{(f.rect.x + vp.x * f.rect.width) * f.pw,
                     (f.rect.y + vp.y * f.rect.height) * f.ph, vp.z};
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memcpy(argv[3].as.ptr, &v, sizeof(Vec3));
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, &v, sizeof(Vec3));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC3;
            out_res->as.v3 = {v.x, v.y, v.z};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_viewport_to_world = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const auto f = CameraRayOps::compute(self, n);
        Vec3 p = Vec3::zero();
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(&p, argv[1].as.ptr, sizeof(Vec3));
        } else if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_VEC3) {
            p = Vec3{argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
        }
        const Vec3 v = CameraRayOps::viewport_to_world(f, n, p);
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memcpy(argv[3].as.ptr, &v, sizeof(Vec3));
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, &v, sizeof(Vec3));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC3;
            out_res->as.v3 = {v.x, v.y, v.z};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_screen_to_world = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const auto f = CameraRayOps::compute(self, n);
        Vec3 p = Vec3::zero();
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(&p, argv[1].as.ptr, sizeof(Vec3));
        } else if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_VEC3) {
            p = Vec3{argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
        }
        const Vec3 vp{(p.x / f.pw - f.rect.x) / f.rw, (p.y / f.ph - f.rect.y) / f.rh, p.z};
        const Vec3 v = CameraRayOps::viewport_to_world(f, n, vp);
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memcpy(argv[3].as.ptr, &v, sizeof(Vec3));
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, &v, sizeof(Vec3));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC3;
            out_res->as.v3 = {v.x, v.y, v.z};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_get_keywords = [](void*, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
                               proscenia_value_t* out_res,
                               proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (h && h->vtable && h->vtable->create_string_array && out_res) {
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_string_array(h, nullptr, 0u, &arr, out_err) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = arr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_get_rect = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            *static_cast<Rect*>(argv[1].as.ptr) = n ? n->sprite_rect : Rect{};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_get_border = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            *static_cast<Vec4*>(argv[1].as.ptr) = n ? n->sprite_border : Vec4{};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_get_pivot = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            // UnityEngine.Sprite.pivot is in sprite rect pixels; serialized m_Pivot is normalized [0..1].
            Vec2 piv{0.0f, 0.0f};
            if (n) {
                piv.x = n->sprite_pivot.x * n->sprite_rect.width;
                piv.y = n->sprite_pivot.y * n->sprite_rect.height;
            }
            *static_cast<Vec2*>(argv[1].as.ptr) = piv;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_get_texture_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !h->vtable->resolve_handle) return PROSCENIA_SCRIPT_OK;
        const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
        if (n && n->sprite_texture && n->sprite_texture->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
            out_res) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, n->sprite_texture->gc_handle, &obj) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_get_texture = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR ||
            !h->vtable->get_gc_handle_intptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* n = self->find_native(argv[0].as.ptr);
        if (n && n->sprite_texture && n->sprite_texture->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
            out_res) {
            void* gc_ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, n->sprite_texture->gc_handle, &gc_ptr) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = gc_ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto shader_find = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || self->cls_shader_ == PROSCENIA_VM_HANDLE_NULL ||
            !h->vtable->create_object) {
            return PROSCENIA_SCRIPT_OK;
        }
        std::string name = "Shader";
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
            name.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
        }
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object(h, self->cls_shader_, &obj, out_err) == PROSCENIA_SCRIPT_OK &&
            obj != PROSCENIA_VM_HANDLE_NULL) {
            (void)self->attach_native(h, obj, 48, name);
            if (out_res) out_res->as.obj = obj;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_set_texture = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
        NativeAssetObject* tex = self->find_native_mut(extract_native_ptr(h, argv[2]));
        if (!tex || (tex->class_id != 28 && tex->class_id != 84)) {
            return PROSCENIA_SCRIPT_OK;
        }
        const NativeAssetObject* mat = self->find_native(extract_native_ptr(h, argv[0]));
        const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        if (mat) {
            auto& slots = self->material_textures_[mat];
            bool found = false;
            for (auto& kv : slots) {
                if (kv.first == name_id) {
                    kv.second = tex;
                    found = true;
                    break;
                }
            }
            if (!found) slots.emplace_back(name_id, tex);
        }
        if (self->texture_bound_cb_ && !tex->file_key.empty() && tex->path_id != 0) {
            NativeAssetObject dummy_mat;
            self->texture_bound_cb_(mat ? *mat : dummy_mat, name_id, *tex);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_get_texture_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 || !h->vtable->resolve_handle) return PROSCENIA_SCRIPT_OK;
        const NativeAssetObject* mat = self->find_native(extract_native_ptr(h, argv[0]));
        const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        if (!mat) return PROSCENIA_SCRIPT_OK;
        auto it = self->material_textures_.find(mat);
        if (it == self->material_textures_.end()) return PROSCENIA_SCRIPT_OK;
        for (const auto& kv : it->second) {
            if (kv.first == name_id && kv.second && kv.second->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, kv.second->gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
                    out_res) {
                    out_res->as.obj = obj;
                }
                return PROSCENIA_SCRIPT_OK;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_get_texture = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 || argv[0].kind != PROSCENIA_VAL_PTR || !argv[0].as.ptr ||
            !h->vtable->get_gc_handle_intptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        const NativeAssetObject* mat = self->find_native(argv[0].as.ptr);
        const int32_t name_id = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        if (!mat) return PROSCENIA_SCRIPT_OK;
        auto it = self->material_textures_.find(mat);
        if (it == self->material_textures_.end()) return PROSCENIA_SCRIPT_OK;
        for (const auto& kv : it->second) {
            if (kv.first == name_id && kv.second && kv.second->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                void* ptr = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, kv.second->gc_handle, &ptr) ==
                        PROSCENIA_SCRIPT_OK &&
                    out_res) {
                    out_res->as.ptr = ptr;
                }
                break;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto rt_get_active = [](void* ud, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
                            proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->resolve_handle || !self->active_rt_ptr_ || !out_res) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (const auto* rt = self->find_native(self->active_rt_ptr_);
            rt && rt->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, rt->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_active = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h) return PROSCENIA_SCRIPT_OK;
        self->active_rt_ptr_ = (argc >= 1) ? extract_native_ptr(h, argv[0]) : nullptr;
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_release_temp = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        void* ptr = extract_native_ptr(h, argv[0]);
        if (self->active_rt_ptr_ && ptr == self->active_rt_ptr_) {
            self->active_rt_ptr_ = nullptr;
        }
        auto* nat = self->find_native_mut(ptr);
        if (!nat || nat->destroyed || nat->class_id != 84) return PROSCENIA_SCRIPT_OK;
        std::vector<uint8_t>().swap(nat->runtime_rgba);
        const bool already_pooled = std::any_of(
            self->temp_rt_pool_.begin(), self->temp_rt_pool_.end(),
            [nat](const UnityObjectBridge::TempRtPoolEntry& e) { return e.nat == nat; });
        if (!already_pooled) {
            self->temp_rt_pool_.push_back(UnityObjectBridge::TempRtPoolEntry{
                nat, nat->rt_width, nat->rt_height, nat->rt_graphics_format,
                nat->rt_depth_format});
            constexpr size_t kMaxTempRtPool = 16u;
            while (self->temp_rt_pool_.size() > kMaxTempRtPool) {
                NativeAssetObject* oldest = self->temp_rt_pool_.front().nat;
                self->temp_rt_pool_.erase(self->temp_rt_pool_.begin());
                if (oldest && !oldest->destroyed) {
                    self->destroy_native_object(h, oldest);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_release = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        void* ptr = extract_native_ptr(h, argv[0]);
        if (self->active_rt_ptr_ && ptr == self->active_rt_ptr_) {
            self->active_rt_ptr_ = nullptr;
        }
        if (auto* nat = self->find_native_mut(ptr); nat && !nat->destroyed && nat->class_id == 84) {
            std::vector<uint8_t>().swap(nat->runtime_rgba);
            ++nat->runtime_tex_gen;
            if (self->texture_destroyed_cb_) {
                self->texture_destroyed_cb_(*nat);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_render = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        auto* cam = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (cam && cam->cam_target_texture && cam->cam_target_texture->class_id == 84 &&
            cam->cam_target_texture->rt_width > 0 && cam->cam_target_texture->rt_height > 0 &&
            self->camera_render_cb_) {
            (void)self->camera_render_cb_(*cam, *cam->cam_target_texture);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_set_rt_impl = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1) {
            self->active_rt_ptr_ = extract_native_ptr(h, argv[0]);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_color_buf = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            struct UnityRenderBuffer {
                int32_t rt_instance_id;
                void* buffer_ptr;
            };
            void* rtp = extract_native_ptr(h, argv[0]);
            const auto* nat = rtp ? self->find_native(rtp) : nullptr;
            UnityRenderBuffer rb{nat ? nat->instance_id : 0, rtp};
            std::memcpy(argv[1].as.ptr, &rb, sizeof(rb));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_set_rt_simple = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            struct UnityRenderBuffer {
                int32_t rt_instance_id;
                void* buffer_ptr;
            };
            UnityRenderBuffer rb{};
            std::memcpy(&rb, argv[0].as.ptr, sizeof(rb));
            self->active_rt_ptr_ = rb.buffer_ptr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mat_set_pass = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1) {
            imm_gfx_states()[self].active_material =
                self->find_native(extract_native_ptr(h, argv[0]));
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_push_matrix = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                             proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self) {
            auto& gs = imm_gfx_states()[self];
            if (gs.matrix_stack.size() < 32u) {
                gs.matrix_stack.emplace_back(gs.proj, gs.view);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_pop_matrix = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self) {
            auto& gs = imm_gfx_states()[self];
            if (!gs.matrix_stack.empty()) {
                gs.proj = gs.matrix_stack.back().first;
                gs.view = gs.matrix_stack.back().second;
                gs.matrix_stack.pop_back();
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_load_ortho = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self) {
            auto& gs = imm_gfx_states()[self];
            gs.proj = gl_ortho(0.0f, 1.0f, 0.0f, 1.0f, -1.0f, 1.0f);
            gs.view = gl_identity();
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_load_pixel_mat = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self) return PROSCENIA_SCRIPT_OK;
        auto& gs = imm_gfx_states()[self];
        if (argc >= 4) {
            gs.proj = gl_ortho(argv[0].as.f32, argv[1].as.f32, argv[2].as.f32, argv[3].as.f32,
                               -1.0f, 1.0f);
        } else {
            const auto* rt = self->active_rt_ptr_ ? self->find_native(self->active_rt_ptr_) : nullptr;
            const float rw = (rt && rt->rt_width > 0) ? static_cast<float>(rt->rt_width)
                                                      : static_cast<float>(self->screen_width_);
            const float rh = (rt && rt->rt_height > 0) ? static_cast<float>(rt->rt_height)
                                                       : static_cast<float>(self->screen_height_);
            gs.proj = gl_ortho(0.0f, rw, 0.0f, rh, -1.0f, 1.0f);
        }
        gs.view = gl_identity();
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_load_proj = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            std::memcpy(imm_gfx_states()[self].proj.m, argv[0].as.ptr, sizeof(float) * 16u);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_set_view = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            std::memcpy(imm_gfx_states()[self].view.m, argv[0].as.ptr, sizeof(float) * 16u);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_mult_mat = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            GlMat4 rhs{};
            std::memcpy(rhs.m, argv[0].as.ptr, sizeof(float) * 16u);
            auto& gs = imm_gfx_states()[self];
            gs.view = gl_mul(gs.view, rhs);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_clear = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                       const proscenia_value_t* argv, proscenia_value_t*,
                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !self->active_rt_ptr_) return PROSCENIA_SCRIPT_OK;
        const auto* rt = self->find_native(self->active_rt_ptr_);
        if (!rt || rt->class_id != 84) return PROSCENIA_SCRIPT_OK;
        const bool clear_color = (argc >= 2) ? (argv[1].as.b != 0) : true;
        if (!clear_color) return PROSCENIA_SCRIPT_OK;
        Color bg{0.0f, 0.0f, 0.0f, 0.0f};
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(&bg, argv[2].as.ptr, sizeof(bg));
        }
        auto& gs = imm_gfx_states()[self];
        if (gs.rt_ops.size() < 256u) {
            RtDrawNowBatch batch{};
            batch.clear = true;
            batch.clear_color = bg;
            gs.rt_ops.emplace_back(rt, std::move(batch));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_blit_simple = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2) return PROSCENIA_SCRIPT_OK;
        const auto* src = self->find_native(extract_native_ptr(h, argv[0]));
        const auto* dst = self->find_native(extract_native_ptr(h, argv[1]));
        if (!dst && self->active_rt_ptr_) dst = self->find_native(self->active_rt_ptr_);
        record_blit_to_rt(self, src, dst, nullptr, Vec2{1.0f, 1.0f}, Vec2{0.0f, 0.0f});
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_blit_scale_off = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2) return PROSCENIA_SCRIPT_OK;
        const auto* src = self->find_native(extract_native_ptr(h, argv[0]));
        const auto* dst = self->find_native(extract_native_ptr(h, argv[1]));
        if (!dst && self->active_rt_ptr_) dst = self->find_native(self->active_rt_ptr_);
        Vec2 scale{1.0f, 1.0f}, offset{0.0f, 0.0f};
        if (argc >= 3) {
            if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                std::memcpy(&scale, argv[2].as.ptr, sizeof(scale));
            } else if (argv[2].kind == PROSCENIA_VAL_VEC2) {
                scale = Vec2{argv[2].as.v2.x, argv[2].as.v2.y};
            }
        }
        if (argc >= 4) {
            if (argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
                std::memcpy(&offset, argv[3].as.ptr, sizeof(offset));
            } else if (argv[3].kind == PROSCENIA_VAL_VEC2) {
                offset = Vec2{argv[3].as.v2.x, argv[3].as.v2.y};
            }
        }
        record_blit_to_rt(self, src, dst, nullptr, scale, offset);
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_blit_material = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 3) return PROSCENIA_SCRIPT_OK;
        const auto* src = self->find_native(extract_native_ptr(h, argv[0]));
        const auto* dst = self->find_native(extract_native_ptr(h, argv[1]));
        if (!dst && self->active_rt_ptr_) dst = self->find_native(self->active_rt_ptr_);
        const auto* mat = self->find_native(extract_native_ptr(h, argv[2]));
        const int32_t pass = (argc >= 4 && argv[3].kind == PROSCENIA_VAL_I32) ? argv[3].as.i32 : -1;
        record_blit_to_rt(self, src, dst, mat, Vec2{1.0f, 1.0f}, Vec2{0.0f, 0.0f}, pass);
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_copy_tex_slice = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 4) return PROSCENIA_SCRIPT_OK;
        // CopyTexture_Slice_Injected(IntPtr src, int srcElement, int srcMip, IntPtr dst, ...)
        const auto* src = self->find_native(extract_native_ptr(h, argv[0]));
        const auto* dst = self->find_native(extract_native_ptr(h, argv[3]));
        record_blit_to_rt(self, src, dst, nullptr, Vec2{1.0f, 1.0f}, Vec2{0.0f, 0.0f});
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_begin = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                       const proscenia_value_t* argv, proscenia_value_t*,
                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            auto& gs = imm_gfx_states()[self];
            gs.gl_mode = argv[0].as.i32;
            gs.gl_pos.clear();
            gs.gl_uv.clear();
            gs.gl_col.clear();
            gs.gl_cur_uv = Vec2{0.0f, 0.0f};
            gs.gl_cur_col = Color{1.0f, 1.0f, 1.0f, 1.0f};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_texcoord2 = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            imm_gfx_states()[self].gl_cur_uv = Vec2{argv[0].as.f32, argv[1].as.f32};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_texcoord_vec = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            Vec2 uv{};
            std::memcpy(&uv, argv[0].as.ptr, sizeof(uv));
            imm_gfx_states()[self].gl_cur_uv = uv;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_color_vec = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            std::memcpy(&imm_gfx_states()[self].gl_cur_col, argv[0].as.ptr, sizeof(Color));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_vertex3 = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 3) {
            auto& gs = imm_gfx_states()[self];
            gs.gl_pos.push_back(Vec3{argv[0].as.f32, argv[1].as.f32, argv[2].as.f32});
            gs.gl_uv.push_back(gs.gl_cur_uv);
            gs.gl_col.push_back(gs.gl_cur_col);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_vertex_vec = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            Vec3 p{};
            std::memcpy(&p, argv[0].as.ptr, sizeof(p));
            auto& gs = imm_gfx_states()[self];
            gs.gl_pos.push_back(p);
            gs.gl_uv.push_back(gs.gl_cur_uv);
            gs.gl_col.push_back(gs.gl_cur_col);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gl_end = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                     proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !self->active_rt_ptr_) return PROSCENIA_SCRIPT_OK;
        auto& gs = imm_gfx_states()[self];
        const auto* rt = self->find_native(self->active_rt_ptr_);
        const auto* mat = gs.active_material;
        if (!rt || rt->class_id != 84 || !mat || gs.gl_pos.size() < 3u) {
            gs.gl_pos.clear();
            gs.gl_uv.clear();
            gs.gl_col.clear();
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* main_tex = self->get_material_texture(mat, "_MainTex");
        const auto* trans_tex = self->get_material_texture(mat, "_TransitionTex");
        const float trans_prog =
            std::clamp(self->get_material_float(mat, "_TransitionProgress").value_or(0.0f), 0.0f, 1.0f);
        if (!main_tex && !trans_tex) {
            gs.gl_pos.clear();
            gs.gl_uv.clear();
            gs.gl_col.clear();
            return PROSCENIA_SCRIPT_OK;
        }
        auto tint_opt = self->get_material_color(mat, "_TintColor");
        if (!tint_opt) tint_opt = self->get_material_color(mat, "_Color");
        const Color tint = tint_opt.value_or(Color{1.0f, 1.0f, 1.0f, 1.0f});
        const float opacity = self->get_material_float(mat, "_Opacity").value_or(1.0f);
        const GlMat4 mvp = gl_mul(gs.proj, gs.view);
        // GL.TRIANGLES = 4, GL.TRIANGLE_STRIP = 5, GL.QUADS = 7
        std::vector<uint32_t> indices;
        const uint32_t n = static_cast<uint32_t>(gs.gl_pos.size());
        if (gs.gl_mode == 7) {
            for (uint32_t i = 0; i + 3u < n; i += 4u) {
                indices.push_back(i);
                indices.push_back(i + 1u);
                indices.push_back(i + 2u);
                indices.push_back(i);
                indices.push_back(i + 2u);
                indices.push_back(i + 3u);
            }
        } else if (gs.gl_mode == 5) {
            for (uint32_t i = 0; i + 2u < n; ++i) {
                indices.push_back(i);
                indices.push_back(i + 1u);
                indices.push_back(i + 2u);
            }
        } else {
            for (uint32_t i = 0; i + 2u < n; i += 3u) {
                indices.push_back(i);
                indices.push_back(i + 1u);
                indices.push_back(i + 2u);
            }
        }
        auto push_gl = [&](const NativeAssetObject* tex_ptr, float extra_a) {
            if (!tex_ptr || (tex_ptr->class_id != 28 && tex_ptr->class_id != 84) ||
                indices.size() < 3u) {
                return;
            }
            const float eff_op = opacity * extra_a;
            if (tint.a * eff_op <= 0.002f) return;
            RtDrawNowCmd cmd{};
            cmd.main_tex = tex_ptr;
            cmd.mat_name = mat->name_utf8;
            cmd.tint = tint;
            cmd.opacity = eff_op;
            std::memcpy(cmd.mvp, mvp.m, sizeof(cmd.mvp));
            cmd.positions = gs.gl_pos;
            cmd.uvs = gs.gl_uv;
            cmd.colors = gs.gl_col;
            cmd.indices = indices;
            if (!gs.rt_ops.empty() && gs.rt_ops.back().first == rt) {
                if (gs.rt_ops.back().second.cmds.size() < 512u) {
                    gs.rt_ops.back().second.cmds.push_back(std::move(cmd));
                }
            } else if (gs.rt_ops.size() < 256u) {
                RtDrawNowBatch batch{};
                batch.clear = false;
                batch.cmds.push_back(std::move(cmd));
                gs.rt_ops.emplace_back(rt, std::move(batch));
            }
        };
        if (trans_tex && trans_prog >= 0.999f) {
            push_gl(trans_tex, 1.0f);
        } else if (trans_tex && trans_prog > 0.001f) {
            push_gl(main_tex, 1.0f - trans_prog);
            push_gl(trans_tex, trans_prog);
        } else {
            push_gl(main_tex, 1.0f);
        }
        gs.gl_pos.clear();
        gs.gl_uv.clear();
        gs.gl_col.clear();
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_draw_mesh = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 4) return PROSCENIA_SCRIPT_OK;
        const auto* mesh = self->find_native(extract_native_ptr(h, argv[0]));
        if (!mesh) return PROSCENIA_SCRIPT_OK;
        const auto* md = self->get_mesh_data(mesh);
        if (!md || md->positions.empty() || md->indices.size() < 3u) return PROSCENIA_SCRIPT_OK;
        const auto* mat = self->find_native(extract_native_ptr(h, argv[3]));
        if (!mat) return PROSCENIA_SCRIPT_OK;

        ImmediateMeshDraw cmd{};
        cmd.mesh = mesh;
        cmd.material = mat;
        cmd.mat_name = mat->name_utf8;
        cmd.submesh = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(cmd.matrix, argv[2].as.ptr, sizeof(cmd.matrix));
        }
        cmd.layer = (argc >= 5 && argv[4].kind == PROSCENIA_VAL_I32) ? argv[4].as.i32 : 0;
        if (argc >= 6) {
            cmd.camera = self->find_native(extract_native_ptr(h, argv[5]));
        }
        cmd.main_tex = self->get_material_texture(mat, "_MainTex");
        cmd.trans_tex = self->get_material_texture(mat, "_TransitionTex");
        cmd.trans_progress = self->get_material_float(mat, "_TransitionProgress").value_or(0.0f);
        auto tint_opt = self->get_material_color(mat, "_TintColor");
        if (!tint_opt) tint_opt = self->get_material_color(mat, "_Color");
        cmd.tint = tint_opt.value_or(Color{1.0f, 1.0f, 1.0f, 1.0f});
        auto op_opt = self->get_material_float(mat, "_Opacity");
        cmd.opacity = op_opt.value_or(1.0f);
        bool has_opacity = op_opt.has_value();
        bool has_depth_cutoff = self->get_material_float(mat, "_DepthAlphaCutoff").has_value();
        if (auto sc_opt = self->get_material_int(mat, "_StencilComp"); sc_opt) {
            cmd.stencil_comp = sc_opt.value();
        }

        if (argc >= 7 && argv[6].kind == PROSCENIA_VAL_PTR && argv[6].as.ptr) {
            const auto* mpb = static_cast<const NativePropBlock*>(argv[6].as.ptr);
            for (const auto& [pid, tp] : mpb->textures) {
                const auto pname = self->shader_prop_name(pid);
                if (pname == "_MainTex" && tp) cmd.main_tex = tp;
                else if (pname == "_TransitionTex" && tp) cmd.trans_tex = tp;
            }
            for (const auto& [pid, c] : mpb->colors) {
                const auto pname = self->shader_prop_name(pid);
                if (pname == "_TintColor" || pname == "_Color") cmd.tint = c;
            }
            for (const auto& [pid, iv] : mpb->ints) {
                if (self->shader_prop_name(pid) == "_StencilComp") {
                    cmd.stencil_comp = iv;
                }
            }
            for (const auto& [pid, fv] : mpb->floats) {
                const auto pname = self->shader_prop_name(pid);
                if (pname == "_TransitionProgress") cmd.trans_progress = fv;
                else if (pname == "_Opacity") {
                    cmd.opacity = fv;
                    has_opacity = true;
                } else if (pname == "_DepthAlphaCutoff") {
                    has_depth_cutoff = true;
                } else if (pname == "_StencilComp") {
                    cmd.stencil_comp = static_cast<int32_t>(std::lround(fv));
                }
            }
        }
        // Depth-only pass (e.g. Naninovel DepthMask shader with ColorMask 0 and _DepthAlphaCutoff)
        // writes only to the depth buffer and must not be rendered as a color quad.
        if (has_depth_cutoff && !has_opacity) {
            cmd.is_depth_only = true;
        } else {
            std::string mlow = cmd.mat_name;
            for (char& ch : mlow) {
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            }
            if (mlow.find("depthmask") != std::string::npos ||
                mlow.find("depthonly") != std::string::npos) {
                cmd.is_depth_only = true;
            }
        }
        cmd.positions = md->positions;
        cmd.uvs = md->uvs;
        cmd.colors = md->colors;
        cmd.indices = md->indices;

        auto& list = imm_gfx_states()[self].pending_draws;
        if (list.size() < 512u) {
            list.push_back(std::move(cmd));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_draw_mesh_now1 = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        static int dmn_log = 0;
        if (dmn_log < 12) {
            ++dmn_log;
            const auto* rt_dbg = (self && self->active_rt_ptr_) ? self->find_native(self->active_rt_ptr_) : nullptr;
            const auto* m_dbg = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            const auto* md_dbg = (self && m_dbg) ? self->get_mesh_data(m_dbg) : nullptr;
            const auto* mat_dbg = self ? imm_gfx_states()[self].active_material : nullptr;
            const auto* mt_dbg = (self && mat_dbg) ? self->get_material_texture(mat_dbg, "_MainTex") : nullptr;
            log_message(LogLevel::Info,
                        "[DMN1-DBG #" + std::to_string(dmn_log) + "] argc=" + std::to_string(argc) +
                            " k0=" + std::to_string(argc > 0 ? argv[0].kind : -1) +
                            " k1=" + std::to_string(argc > 1 ? argv[1].kind : -1) +
                            " k2=" + std::to_string(argc > 2 ? argv[2].kind : -1) +
                            " rt=" + (rt_dbg ? (rt_dbg->name_utf8 + " " + std::to_string(rt_dbg->rt_width) + "x" + std::to_string(rt_dbg->rt_height)) : "null") +
                            " mesh=" + (m_dbg ? m_dbg->name_utf8 : "null") +
                            " v=" + std::to_string(md_dbg ? md_dbg->positions.size() : 0) +
                            " i=" + std::to_string(md_dbg ? md_dbg->indices.size() : 0) +
                            " mat=" + (mat_dbg ? mat_dbg->name_utf8 : "null") +
                            " tex=" + (mt_dbg ? mt_dbg->name_utf8 : "null"));
        }
        if (!self || !h || argc < 3 || !self->active_rt_ptr_) return PROSCENIA_SCRIPT_OK;
        const auto* rt = self->find_native(self->active_rt_ptr_);
        const auto* mesh = self->find_native(extract_native_ptr(h, argv[0]));
        if (!mesh || !rt) return PROSCENIA_SCRIPT_OK;
        Vec3 pos{0.0f, 0.0f, 0.0f};
        Quat rot{0.0f, 0.0f, 0.0f, 1.0f};
        if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr &&
            argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(&pos, argv[1].as.ptr, sizeof(pos));
            std::memcpy(&rot, argv[2].as.ptr, sizeof(rot));
        } else if (argc >= 4 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr &&
                   argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memcpy(&pos, argv[2].as.ptr, sizeof(pos));
            std::memcpy(&rot, argv[3].as.ptr, sizeof(rot));
        }
        record_draw_mesh_now(self, rt, mesh, gl_from_pos_rot(pos, rot));
        return PROSCENIA_SCRIPT_OK;
    };
    auto gfx_draw_mesh_now2 = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 || !self->active_rt_ptr_) return PROSCENIA_SCRIPT_OK;
        const auto* rt = self->find_native(self->active_rt_ptr_);
        const auto* mesh = self->find_native(extract_native_ptr(h, argv[0]));
        if (!mesh || !rt) return PROSCENIA_SCRIPT_OK;
        GlMat4 model = gl_identity();
        if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(model.m, argv[1].as.ptr, sizeof(model.m));
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(model.m, argv[2].as.ptr, sizeof(model.m));
        }
        record_draw_mesh_now(self, rt, mesh, model);
        return PROSCENIA_SCRIPT_OK;
    };

    struct CamMainOps {
        static const NativeAssetObject* find(UnityObjectBridge* self) {
            if (!self) return nullptr;
            const NativeAssetObject* best = nullptr;
            for (const auto& up : self->objects_) {
                const auto* c = up.get();
                if (!c || c->class_id != 20 || !c->enabled || !c->owner_go ||
                    !c->owner_go->active_self || c->owner_go->is_prefab_template ||
                    c->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                    continue;
                }
                if (c->owner_go->tag == 5u ||
                    c->owner_go->name_utf8.find("Main") != std::string::npos) {
                    return c;
                }
                if (!best) best = c;
            }
            return best;
        }
    };
    auto cam_get_main_obj = [](void* ud, proscenia_script_host_t* h, uint32_t,
                               const proscenia_value_t*, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->resolve_handle || !out_res) return PROSCENIA_SCRIPT_OK;
        if (const auto* best = CamMainOps::find(self)) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, best->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_get_main_inj = [](void* ud, proscenia_script_host_t* h, uint32_t,
                               const proscenia_value_t*, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->get_gc_handle_intptr || !out_res) return PROSCENIA_SCRIPT_OK;
        if (const auto* best = CamMainOps::find(self)) {
            void* p = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, best->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = p;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_get_bounds = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        struct {
            Vec3 center;
            Vec3 extents;
        } b{};
        const auto* n =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        const float ppu = (n && n->sprite_pixels_to_units > 1e-4f) ? n->sprite_pixels_to_units
                                                                   : 100.0f;
        const float w = (n && n->sprite_rect.width > 0.0f) ? (n->sprite_rect.width / ppu) : 1.0f;
        const float hh =
            (n && n->sprite_rect.height > 0.0f) ? (n->sprite_rect.height / ppu) : 1.0f;
        const float px = n ? n->sprite_pivot.x : 0.5f;
        const float py = n ? n->sprite_pivot.y : 0.5f;
        b.center = {(0.5f - px) * w, (0.5f - py) * hh, 0.0f};
        b.extents = {0.5f * w, 0.5f * hh, 0.0f};
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &b, sizeof(b));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_BYTES;
            out_res->as.bytes.size = static_cast<uint32_t>(sizeof(b));
            std::memcpy(out_res->as.bytes.data, &b, sizeof(b));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mesh_get_bounds_fn = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float b[6]{0, 0, 0, 0, 0, 0};
        if (self && argc >= 1) {
            const auto* m = self->find_native(extract_native_ptr(h, argv[0]));
            const auto* md = m ? self->get_mesh_data(m) : nullptr;
            if (md && !md->positions.empty()) {
                Vec3 mn = md->positions[0], mx = md->positions[0];
                for (const auto& p : md->positions) {
                    mn.x = std::min(mn.x, p.x); mx.x = std::max(mx.x, p.x);
                    mn.y = std::min(mn.y, p.y); mx.y = std::max(mx.y, p.y);
                    mn.z = std::min(mn.z, p.z); mx.z = std::max(mx.z, p.z);
                }
                b[0] = (mn.x + mx.x) * 0.5f; b[1] = (mn.y + mx.y) * 0.5f; b[2] = (mn.z + mx.z) * 0.5f;
                b[3] = (mx.x - mn.x) * 0.5f; b[4] = (mx.y - mn.y) * 0.5f; b[5] = (mx.z - mn.z) * 0.5f;
            }
        }
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, b, sizeof(b));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_BYTES;
            out_res->as.bytes.size = static_cast<uint32_t>(sizeof(b));
            std::memcpy(out_res->as.bytes.data, b, sizeof(b));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto renderer_get_bounds_fn = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        struct {
            Vec3 center;
            Vec3 extents;
        } b{};
        if (const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr) {
            Vec3 scale{1.0f, 1.0f, 1.0f};
            if (n->owner_go && n->owner_go->transform) {
                const auto* cur = n->owner_go->transform;
                int guard = 0;
                Vec3 pos = Vec3::zero();
                while (cur && guard++ < 64) {
                    pos.x = pos.x * cur->local_scale.x + cur->local_position.x;
                    pos.y = pos.y * cur->local_scale.y + cur->local_position.y;
                    pos.z = pos.z * cur->local_scale.z + cur->local_position.z;
                    scale.x *= cur->local_scale.x;
                    scale.y *= cur->local_scale.y;
                    scale.z *= cur->local_scale.z;
                    cur = cur->parent;
                }
                b.center = pos;
            }
            if (n->class_id == 212) {
                Vec2 sz{1.0f, 1.0f};
                if (n->sr_has_size) {
                    sz = n->sr_size;
                } else if (n->sr_sprite) {
                    const float ppu = n->sr_sprite->sprite_pixels_to_units > 1e-4f
                                          ? n->sr_sprite->sprite_pixels_to_units
                                          : 100.0f;
                    sz.x = n->sr_sprite->sprite_rect.width / ppu;
                    sz.y = n->sr_sprite->sprite_rect.height / ppu;
                }
                if (n->sr_sprite) {
                    b.center.x += (0.5f - n->sr_sprite->sprite_pivot.x) * sz.x * scale.x;
                    b.center.y += (0.5f - n->sr_sprite->sprite_pivot.y) * sz.y * scale.y;
                }
                b.extents = {std::fabs(sz.x * scale.x) * 0.5f,
                             std::fabs(sz.y * scale.y) * 0.5f, 0.5f};
            } else {
                b.extents = {std::fabs(scale.x) * 0.5f, std::fabs(scale.y) * 0.5f,
                             std::fabs(scale.z) * 0.5f};
            }
        }
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &b, sizeof(b));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_BYTES;
            out_res->as.bytes.size = static_cast<uint32_t>(sizeof(b));
            std::memcpy(out_res->as.bytes.data, &b, sizeof(b));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_get_vertices = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !h->vtable->create_object_array ||
            !h->vtable->write_array_data) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
        const auto cls_v2 =
            self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Vector2");
        if (cls_v2 == PROSCENIA_VM_HANDLE_NULL) return PROSCENIA_SCRIPT_OK;
        if (const auto* rd = get_sprite_rd_mesh(self->assets_, n); rd && !rd->vertices.empty()) {
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object_array(h, cls_v2, nullptr, rd->vertices.size(), &arr,
                                               out_err) == PROSCENIA_SCRIPT_OK &&
                arr != PROSCENIA_VM_HANDLE_NULL) {
                (void)h->vtable->write_array_data(h, arr, 0u, rd->vertices.data(),
                                                  rd->vertices.size() * sizeof(Vec2));
                if (out_res) out_res->as.obj = arr;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        const float ppu = (n && n->sprite_pixels_to_units > 1e-4f) ? n->sprite_pixels_to_units
                                                                   : 100.0f;
        const float w = (n && n->sprite_rect.width > 0.0f) ? n->sprite_rect.width : 100.0f;
        const float hh = (n && n->sprite_rect.height > 0.0f) ? n->sprite_rect.height : 100.0f;
        const float px = n ? n->sprite_pivot.x * w : (w * 0.5f);
        const float py = n ? n->sprite_pivot.y * hh : (hh * 0.5f);
        const Vec2 verts[4] = {
            {-px / ppu, -py / ppu},
            {(w - px) / ppu, -py / ppu},
            {(w - px) / ppu, (hh - py) / ppu},
            {-px / ppu, (hh - py) / ppu},
        };
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object_array(h, cls_v2, nullptr, 4u, &arr, out_err) ==
                PROSCENIA_SCRIPT_OK &&
            arr != PROSCENIA_VM_HANDLE_NULL) {
            (void)h->vtable->write_array_data(h, arr, 0u, verts, sizeof(verts));
            if (out_res) out_res->as.obj = arr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_get_triangles = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->create_object_array || !h->vtable->write_array_data) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto cls_u16 = self->resolve_class(h, "mscorlib", "System", "UInt16");
        if (cls_u16 == PROSCENIA_VM_HANDLE_NULL) return PROSCENIA_SCRIPT_OK;
        const auto* n = (argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        if (const auto* rd = get_sprite_rd_mesh(self->assets_, n); rd && !rd->triangles.empty()) {
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object_array(h, cls_u16, nullptr, rd->triangles.size(), &arr,
                                               out_err) == PROSCENIA_SCRIPT_OK &&
                arr != PROSCENIA_VM_HANDLE_NULL) {
                (void)h->vtable->write_array_data(h, arr, 0u, rd->triangles.data(),
                                                  rd->triangles.size() * sizeof(uint16_t));
                if (out_res) out_res->as.obj = arr;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        const uint16_t tris[6] = {0, 1, 2, 0, 2, 3};
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object_array(h, cls_u16, nullptr, 6u, &arr, out_err) ==
                PROSCENIA_SCRIPT_OK &&
            arr != PROSCENIA_VM_HANDLE_NULL) {
            (void)h->vtable->write_array_data(h, arr, 0u, tris, sizeof(tris));
            if (out_res) out_res->as.obj = arr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sprite_get_uv = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !h->vtable->create_object_array ||
            !h->vtable->write_array_data) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
        const auto cls_v2 =
            self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Vector2");
        if (cls_v2 == PROSCENIA_VM_HANDLE_NULL) return PROSCENIA_SCRIPT_OK;
        if (const auto* rd = get_sprite_rd_mesh(self->assets_, n); rd && !rd->uvs.empty()) {
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object_array(h, cls_v2, nullptr, rd->uvs.size(), &arr,
                                               out_err) == PROSCENIA_SCRIPT_OK &&
                arr != PROSCENIA_VM_HANDLE_NULL) {
                (void)h->vtable->write_array_data(h, arr, 0u, rd->uvs.data(),
                                                  rd->uvs.size() * sizeof(Vec2));
                if (out_res) out_res->as.obj = arr;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
        if (n && n->sprite_texture && n->sprite_texture->rt_width > 0 &&
            n->sprite_texture->rt_height > 0 && n->sprite_rect.width > 0.0f &&
            n->sprite_rect.height > 0.0f) {
            const float tw = static_cast<float>(n->sprite_texture->rt_width);
            const float th = static_cast<float>(n->sprite_texture->rt_height);
            u0 = n->sprite_rect.x / tw;
            v0 = n->sprite_rect.y / th;
            u1 = (n->sprite_rect.x + n->sprite_rect.width) / tw;
            v1 = (n->sprite_rect.y + n->sprite_rect.height) / th;
        }
        const Vec2 uvs[4] = {{u0, v0}, {u1, v0}, {u1, v1}, {u0, v1}};
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object_array(h, cls_v2, nullptr, 4u, &arr, out_err) ==
                PROSCENIA_SCRIPT_OK &&
            arr != PROSCENIA_VM_HANDLE_NULL) {
            (void)h->vtable->write_array_data(h, arr, 0u, uvs, sizeof(uvs));
            if (out_res) out_res->as.obj = arr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_get_custom_range = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool v = false;
        if (self && argc >= 1) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                v = n->sm_custom_range;
            }
        }
        if (res) {
            res->kind = PROSCENIA_VAL_BOOL;
            res->as.b = v ? 1u : 0u;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_set_custom_range = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->sm_custom_range = (argv[1].kind == PROSCENIA_VAL_BOOL) ? (argv[1].as.b != 0u)
                                                                          : (argv[1].as.i32 != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_get_front_order = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t v = 0;
        if (self && argc >= 1) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                v = n->sm_front_sorting_order;
            }
        }
        if (res) {
            res->kind = PROSCENIA_VAL_I32;
            res->as.i32 = v;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_set_front_order = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_I32) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->sm_front_sorting_order = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_get_back_order = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t v = 0;
        if (self && argc >= 1) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                v = n->sm_back_sorting_order;
            }
        }
        if (res) {
            res->kind = PROSCENIA_VAL_I32;
            res->as.i32 = v;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_set_back_order = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_I32) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->sm_back_sorting_order = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_get_front_layer = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t v = 0;
        if (self && argc >= 1) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                v = n->sm_front_sorting_layer_id;
            }
        }
        if (res) {
            res->kind = PROSCENIA_VAL_I32;
            res->as.i32 = v;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_set_front_layer = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_I32) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->sm_front_sorting_layer_id = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_get_back_layer = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t v = 0;
        if (self && argc >= 1) {
            if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                v = n->sm_back_sorting_layer_id;
            }
        }
        if (res) {
            res->kind = PROSCENIA_VAL_I32;
            res->as.i32 = v;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_set_back_layer = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_I32) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->sm_back_sorting_layer_id = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };

    const struct { const char* sig; proscenia_icall_fn fn; } bindings[] = {
        {"UnityEngine.Camera::set_depth", cam_set_depth},
        {"UnityEngine.Camera::set_depth_Injected", cam_set_depth},
        {"UnityEngine.Camera::get_depth", cam_get_depth},
        {"UnityEngine.Camera::get_depth_Injected", cam_get_depth},
        {"UnityEngine.Camera::set_orthographic", cam_set_ortho},
        {"UnityEngine.Camera::set_orthographic_Injected", cam_set_ortho},
        {"UnityEngine.Camera::get_orthographic", cam_get_ortho},
        {"UnityEngine.Camera::get_orthographic_Injected", cam_get_ortho},
        {"UnityEngine.Camera::set_orthographicSize", cam_set_ortho_sz},
        {"UnityEngine.Camera::set_orthographicSize_Injected", cam_set_ortho_sz},
        {"UnityEngine.Camera::get_orthographicSize", cam_get_ortho_sz},
        {"UnityEngine.Camera::get_orthographicSize_Injected", cam_get_ortho_sz},
        {"UnityEngine.Camera::set_fieldOfView", cam_set_fov},
        {"UnityEngine.Camera::set_fieldOfView_Injected", cam_set_fov},
        {"UnityEngine.Camera::get_fieldOfView", cam_get_fov},
        {"UnityEngine.Camera::get_fieldOfView_Injected", cam_get_fov},
        {"UnityEngine.Camera::set_nearClipPlane", cam_set_near},
        {"UnityEngine.Camera::set_nearClipPlane_Injected", cam_set_near},
        {"UnityEngine.Camera::get_nearClipPlane", cam_get_near},
        {"UnityEngine.Camera::get_nearClipPlane_Injected", cam_get_near},
        {"UnityEngine.Camera::set_farClipPlane", cam_set_far},
        {"UnityEngine.Camera::set_farClipPlane_Injected", cam_set_far},
        {"UnityEngine.Camera::get_farClipPlane", cam_get_far},
        {"UnityEngine.Camera::get_farClipPlane_Injected", cam_get_far},
        {"UnityEngine.Camera::set_cullingMask", cam_set_culling},
        {"UnityEngine.Camera::set_cullingMask_Injected", cam_set_culling},
        {"UnityEngine.Camera::get_cullingMask", cam_get_culling},
        {"UnityEngine.Camera::get_cullingMask_Injected", cam_get_culling},
        {"UnityEngine.Camera::set_clearFlags", cam_set_clear},
        {"UnityEngine.Camera::set_clearFlags_Injected", cam_set_clear},
        {"UnityEngine.Camera::get_clearFlags", cam_get_clear},
        {"UnityEngine.Camera::get_clearFlags_Injected", cam_get_clear},
        {"UnityEngine.Camera::get_cameraType",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             int32_t ct = 1; // UnityEngine.CameraType.Game
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && h && argc >= 1) {
                 if (const auto* cam = self->find_native(extract_native_ptr(h, argv[0]))) {
                     ct = cam->cam_type;
                 }
             }
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = ct;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Camera::get_cameraType_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             int32_t ct = 1; // UnityEngine.CameraType.Game
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && h && argc >= 1) {
                 if (const auto* cam = self->find_native(extract_native_ptr(h, argv[0]))) {
                     ct = cam->cam_type;
                 }
             }
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = ct;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Camera::set_cameraType",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && h && argc >= 2) {
                 if (auto* cam = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     cam->cam_type = argv[1].as.i32;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Camera::set_cameraType_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && h && argc >= 2) {
                 if (auto* cam = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     cam->cam_type = argv[1].as.i32;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Camera::set_backgroundColor", cam_set_bg},
        {"UnityEngine.Camera::set_backgroundColor_Injected", cam_set_bg},
        {"UnityEngine.Camera::get_backgroundColor", cam_get_bg},
        {"UnityEngine.Camera::get_backgroundColor_Injected", cam_get_bg},
        {"UnityEngine.Camera::set_allowHDR", cam_set_f32},
        {"UnityEngine.Camera::set_allowHDR_Injected", cam_set_f32},
        {"UnityEngine.Camera::set_allowMSAA", cam_set_f32},
        {"UnityEngine.Camera::set_allowMSAA_Injected", cam_set_f32},
        {"UnityEngine.Camera::set_useOcclusionCulling", cam_set_f32},
        {"UnityEngine.Camera::set_useOcclusionCulling_Injected", cam_set_f32},
        {"UnityEngine.Camera::Render", cam_render},
        {"UnityEngine.Camera::Render_Injected", cam_render},
        {"UnityEngine.Camera::get_targetTexture", cam_get_target_tex_obj},
        {"UnityEngine.Camera::get_targetTexture_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_PTR;
                 out_res->as.ptr = nullptr;
             }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || !h || argc < 1 || !h->vtable->get_gc_handle_intptr) {
                 return PROSCENIA_SCRIPT_OK;
             }
             if (const auto* cam = self->find_native(extract_native_ptr(h, argv[0]));
                 cam && cam->cam_target_texture &&
                 cam->cam_target_texture->gc_handle != PROSCENIA_VM_HANDLE_NULL && out_res) {
                 void* gc_ptr = nullptr;
                 if (h->vtable->get_gc_handle_intptr(h, cam->cam_target_texture->gc_handle,
                                                     &gc_ptr) == PROSCENIA_SCRIPT_OK) {
                     out_res->as.ptr = gc_ptr;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Camera::set_targetTexture", cam_set_target_tex},
        {"UnityEngine.Camera::set_targetTexture_Injected", cam_set_target_tex},
        {"UnityEngine.Camera::get_depthTextureMode", cam_zero_i32},
        {"UnityEngine.Camera::get_depthTextureMode_Injected", cam_zero_i32},
        {"UnityEngine.Camera::set_depthTextureMode", cam_set_f32},
        {"UnityEngine.Camera::set_depthTextureMode_Injected", cam_set_f32},
        {"UnityEngine.Camera::get_renderingPath", cam_zero_i32},
        {"UnityEngine.Camera::get_renderingPath_Injected", cam_zero_i32},
        {"UnityEngine.Camera::set_renderingPath", cam_set_f32},
        {"UnityEngine.Camera::set_renderingPath_Injected", cam_set_f32},
        {"UnityEngine.Camera::get_aspect", cam_aspect},
        {"UnityEngine.Camera::get_aspect_Injected", cam_aspect},
        {"UnityEngine.Camera::set_aspect", cam_set_f32},
        {"UnityEngine.Camera::set_aspect_Injected", cam_set_f32},
        {"UnityEngine.Camera::get_rect", cam_get_rect},
        {"UnityEngine.Camera::get_rect_Injected", cam_get_rect},
        {"UnityEngine.Camera::set_rect", cam_set_rect},
        {"UnityEngine.Camera::set_rect_Injected", cam_set_rect},
        {"UnityEngine.Camera::get_lensShift", cam_get_lens_shift},
        {"UnityEngine.Camera::get_lensShift_Injected", cam_get_lens_shift},
        {"UnityEngine.Camera::set_lensShift", cam_set_lens_shift},
        {"UnityEngine.Camera::set_lensShift_Injected", cam_set_lens_shift},
        {"UnityEngine.Camera::get_gateFit", cam_get_gate_fit},
        {"UnityEngine.Camera::get_gateFit_Injected", cam_get_gate_fit},
        {"UnityEngine.Camera::set_gateFit", tr_noop},
        {"UnityEngine.Camera::set_gateFit_Injected", tr_noop},
        {"UnityEngine.Camera::get_focusDistance", cam_get_focus_dist},
        {"UnityEngine.Camera::get_focusDistance_Injected", cam_get_focus_dist},
        {"UnityEngine.Camera::set_focusDistance", tr_noop},
        {"UnityEngine.Camera::set_focusDistance_Injected", tr_noop},
        {"UnityEngine.Camera::get_usePhysicalProperties", rt_false},
        {"UnityEngine.Camera::get_usePhysicalProperties_Injected", rt_false},
        {"UnityEngine.Camera::set_usePhysicalProperties", tr_noop},
        {"UnityEngine.Camera::set_usePhysicalProperties_Injected", tr_noop},
        {"UnityEngine.Camera::get_sensorSize", cam_get_sensor_size},
        {"UnityEngine.Camera::get_sensorSize_Injected", cam_get_sensor_size},
        {"UnityEngine.Camera::set_sensorSize", tr_noop},
        {"UnityEngine.Camera::set_sensorSize_Injected", tr_noop},
        {"UnityEngine.Camera::get_focalLength", cam_get_focal_len},
        {"UnityEngine.Camera::get_focalLength_Injected", cam_get_focal_len},
        {"UnityEngine.Camera::set_focalLength", tr_noop},
        {"UnityEngine.Camera::set_focalLength_Injected", tr_noop},
        {"UnityEngine.Camera::FieldOfViewToFocalLength",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             const float fov_deg = (argc >= 1) ? argv[0].as.f32 : 60.0f;
             const float sensor_h = (argc >= 2) ? argv[1].as.f32 : 24.0f;
             const float rad = fov_deg * 0.5f * 0.0174532925f;
             const float t = std::tan(rad);
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_F32;
                 out_res->as.f32 = (t > 1e-5f) ? (sensor_h * 0.5f / t) : 50.0f;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Camera::get_iso", cam_get_iso},
        {"UnityEngine.Camera::get_iso_Injected", cam_get_iso},
        {"UnityEngine.Camera::get_shutterSpeed", cam_get_shutter},
        {"UnityEngine.Camera::get_shutterSpeed_Injected", cam_get_shutter},
        {"UnityEngine.Camera::get_aperture", cam_get_aperture},
        {"UnityEngine.Camera::get_aperture_Injected", cam_get_aperture},
        {"UnityEngine.Camera::get_bladeCount", cam_get_blade_count},
        {"UnityEngine.Camera::get_bladeCount_Injected", cam_get_blade_count},
        {"UnityEngine.Camera::get_curvature", cam_get_curvature},
        {"UnityEngine.Camera::get_curvature_Injected", cam_get_curvature},
        {"UnityEngine.Camera::get_barrelClipping", cam_get_barrel_clip},
        {"UnityEngine.Camera::get_barrelClipping_Injected", cam_get_barrel_clip},
        {"UnityEngine.Camera::get_anamorphism", shader_zero_f32},
        {"UnityEngine.Camera::get_anamorphism_Injected", shader_zero_f32},
        {"UnityEngine.Camera::get_pixelRect", cam_get_pixel_rect},
        {"UnityEngine.Camera::get_pixelRect_Injected", cam_get_pixel_rect},
        {"UnityEngine.Camera::get_pixelWidth", cam_get_pixel_w},
        {"UnityEngine.Camera::get_pixelWidth_Injected", cam_get_pixel_w},
        {"UnityEngine.Camera::get_pixelHeight", cam_get_pixel_h},
        {"UnityEngine.Camera::get_pixelHeight_Injected", cam_get_pixel_h},
        {"UnityEngine.Camera::ScreenPointToRay", cam_screen_point_to_ray},
        {"UnityEngine.Camera::ScreenPointToRay_Injected", cam_screen_point_to_ray},
        {"UnityEngine.Camera::ViewportPointToRay", cam_viewport_point_to_ray},
        {"UnityEngine.Camera::ViewportPointToRay_Injected", cam_viewport_point_to_ray},
        {"UnityEngine.Camera::get_targetDisplay", cam_zero_i32},
        {"UnityEngine.Camera::get_targetDisplay_Injected", cam_zero_i32},
        {"UnityEngine.Camera::ScreenToViewportPoint", cam_screen_to_viewport},
        {"UnityEngine.Camera::ScreenToViewportPoint_Injected", cam_screen_to_viewport},
        {"UnityEngine.Camera::ViewportToScreenPoint", cam_viewport_to_screen},
        {"UnityEngine.Camera::ViewportToScreenPoint_Injected", cam_viewport_to_screen},
        {"UnityEngine.Camera::WorldToScreenPoint", cam_world_to_screen},
        {"UnityEngine.Camera::WorldToScreenPoint_Injected", cam_world_to_screen},
        {"UnityEngine.Camera::ScreenToWorldPoint", cam_screen_to_world},
        {"UnityEngine.Camera::ScreenToWorldPoint_Injected", cam_screen_to_world},
        {"UnityEngine.Camera::WorldToViewportPoint", cam_world_to_viewport},
        {"UnityEngine.Camera::WorldToViewportPoint_Injected", cam_world_to_viewport},
        {"UnityEngine.Camera::ViewportToWorldPoint", cam_viewport_to_world},
        {"UnityEngine.Camera::ViewportToWorldPoint_Injected", cam_viewport_to_world},
        {"UnityEngine.Camera::GetAllCamerasCount", cam_zero_i32},
        {"UnityEngine.Camera::GetAllCamerasImpl", cam_zero_i32},
        {"UnityEngine.Camera::get_main", cam_get_main_obj},
        {"UnityEngine.Camera::get_main_Injected", cam_get_main_inj},
        {"UnityEngine.Camera::get_currentInternal", canvas_null_ptr},
        {"UnityEngine.Camera::get_currentInternal_Injected", canvas_null_ptr},
        {"UnityEngine.Camera::SetupCurrent", tr_noop},
        {"UnityEngine.Camera::SetupCurrent_Injected", tr_noop},
        // UnityEngine.Light (class_id 108) property icalls (plain + _Injected).
        {"UnityEngine.Light::get_color",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             const Color c = n ? n->light_color : Color{1.0f, 1.0f, 1.0f, 1.0f};
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &c, sizeof(Color));
             } else if (out_res) {
                 out_res->kind = PROSCENIA_VAL_VEC4;
                 out_res->as.v4 = {c.r, c.g, c.b, c.a};
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_color_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             const Color c = n ? n->light_color : Color{1.0f, 1.0f, 1.0f, 1.0f};
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &c, sizeof(Color));
             } else if (out_res) {
                 out_res->kind = PROSCENIA_VAL_VEC4;
                 out_res->as.v4 = {c.r, c.g, c.b, c.a};
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_color",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                     std::memcpy(&n->light_color, argv[1].as.ptr, sizeof(Color));
                 } else if (argv[1].kind == PROSCENIA_VAL_VEC4) {
                     n->light_color = Color{argv[1].as.v4.x, argv[1].as.v4.y, argv[1].as.v4.z, argv[1].as.v4.w};
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_color_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                     std::memcpy(&n->light_color, argv[1].as.ptr, sizeof(Color));
                 } else if (argv[1].kind == PROSCENIA_VAL_VEC4) {
                     n->light_color = Color{argv[1].as.v4.x, argv[1].as.v4.y, argv[1].as.v4.z, argv[1].as.v4.w};
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_intensity",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = n ? n->light_intensity : 1.0f; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_intensity_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = n ? n->light_intensity : 1.0f; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_intensity",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_intensity = argv[1].as.f32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_intensity_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_intensity = argv[1].as.f32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_range",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = n ? n->light_range : 10.0f; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_range_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = n ? n->light_range : 10.0f; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_range",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_range = argv[1].as.f32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_range_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_range = argv[1].as.f32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_type",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = n ? n->light_type : 2; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_type_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = n ? n->light_type : 2; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_type",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_type = argv[1].as.i32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_type_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_type = argv[1].as.i32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_spotAngle",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = n ? n->light_spot_angle : 30.0f; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_spotAngle_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = n ? n->light_spot_angle : 30.0f; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_spotAngle",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_spot_angle = argv[1].as.f32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_spotAngle_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_spot_angle = argv[1].as.f32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_innerSpotAngle",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = n ? n->light_inner_spot_angle : 21.8f; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_innerSpotAngle_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = n ? n->light_inner_spot_angle : 21.8f; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_innerSpotAngle",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_inner_spot_angle = argv[1].as.f32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_innerSpotAngle_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_inner_spot_angle = argv[1].as.f32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_colorTemperature",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = n ? n->light_color_temp : 6570.0f; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_colorTemperature_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = n ? n->light_color_temp : 6570.0f; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_colorTemperature",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_color_temp = argv[1].as.f32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_colorTemperature_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_color_temp = argv[1].as.f32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_useColorTemperature",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = (n && n->light_use_color_temp) ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_useColorTemperature_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = (n && n->light_use_color_temp) ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_useColorTemperature",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_use_color_temp = (argv[1].as.b != 0);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_useColorTemperature_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_use_color_temp = (argv[1].as.b != 0);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_shadows",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = n ? n->light_shadows : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_shadows_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = n ? n->light_shadows : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_shadows",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_shadows = argv[1].as.i32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_shadows_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_shadows = argv[1].as.i32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_shadowStrength",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = n ? n->light_shadow_strength : 1.0f; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_shadowStrength_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = n ? n->light_shadow_strength : 1.0f; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_shadowStrength",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_shadow_strength = argv[1].as.f32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_shadowStrength_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_shadow_strength = argv[1].as.f32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_cullingMask",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = n ? n->light_culling_mask : -1; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_cullingMask_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = n ? n->light_culling_mask : -1; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_cullingMask",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_culling_mask = argv[1].as.i32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_cullingMask_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_culling_mask = argv[1].as.i32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_renderingLayerMask",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = static_cast<int32_t>(n ? n->light_rendering_layer_mask : 1u); }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_renderingLayerMask_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = static_cast<int32_t>(n ? n->light_rendering_layer_mask : 1u); }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_renderingLayerMask",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_rendering_layer_mask = static_cast<uint32_t>(argv[1].as.i32);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_renderingLayerMask_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_rendering_layer_mask = static_cast<uint32_t>(argv[1].as.i32);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_cookie",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_OBJECT; out_res->as.obj = PROSCENIA_VM_HANDLE_NULL; }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (n && n->light_cookie && n->light_cookie->gc_handle != PROSCENIA_VM_HANDLE_NULL && out_res && h->vtable->resolve_handle) {
                 proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                 if (h->vtable->resolve_handle(h, n->light_cookie->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                     out_res->as.obj = obj;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_cookie_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_PTR; out_res->as.ptr = nullptr; }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (n && n->light_cookie && n->light_cookie->gc_handle != PROSCENIA_VM_HANDLE_NULL && out_res && h->vtable->get_gc_handle_intptr) {
                 void* gc_ptr = nullptr;
                 if (h->vtable->get_gc_handle_intptr(h, n->light_cookie->gc_handle, &gc_ptr) == PROSCENIA_SCRIPT_OK) {
                     out_res->as.ptr = gc_ptr;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_cookie",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_cookie = self->find_native_mut(extract_native_ptr(h, argv[1]));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_cookie_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->light_cookie = self->find_native_mut(extract_native_ptr(h, argv[1]));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_cookieSize",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = n ? n->light_cookie_size : 10.0f; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_cookieSize_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = n ? n->light_cookie_size : 10.0f; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_cookieSize", cam_set_f32},
        {"UnityEngine.Light::set_cookieSize_Injected", cam_set_f32},
        {"UnityEngine.Light::get_bounceIntensity",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = n ? n->light_bounce_intensity : 1.0f; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_bounceIntensity_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = n ? n->light_bounce_intensity : 1.0f; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_bounceIntensity", cam_set_f32},
        {"UnityEngine.Light::set_bounceIntensity_Injected", cam_set_f32},
        {"UnityEngine.Light::get_lightmapBakeType", cam_zero_i32},
        {"UnityEngine.Light::get_lightmapBakeType_Injected", cam_zero_i32},
        {"UnityEngine.Light::get_bakingOutput_Injected",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memset(argv[1].as.ptr, 0, 20u);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_useBoundingSphereOverride",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = (n && n->light_use_bounding_sphere_override) ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::get_useBoundingSphereOverride_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = (n && n->light_use_bounding_sphere_override) ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_useBoundingSphereOverride", tr_noop},
        {"UnityEngine.Light::set_useBoundingSphereOverride_Injected", tr_noop},
        {"UnityEngine.Light::get_boundingSphereOverride_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             const Vec4 v = n ? n->light_bounding_sphere_override : Vec4{0.0f, 0.0f, 0.0f, 0.0f};
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &v, sizeof(Vec4));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Light::set_boundingSphereOverride_Injected", tr_noop},
        {"UnityEngine.Rendering.SortingGroup::get_invalidSortingGroupID", cam_zero_i32},
        {"UnityEngine.Rendering.SortingGroup::GetSortingGroupByIndex", canvas_null_ptr},
        {"UnityEngine.Rendering.SortingGroup::GetSortingGroupByIndex_Injected", canvas_null_ptr},
        {"UnityEngine.Rendering.SortingGroup::get_sortingGroupID", cam_zero_i32},
        {"UnityEngine.Rendering.SortingGroup::get_sortingGroupID_Injected", cam_zero_i32},
        {"UnityEngine.Rendering.SortingGroup::get_sortingGroupOrder", cam_zero_i32},
        {"UnityEngine.Rendering.SortingGroup::get_sortingGroupOrder_Injected", cam_zero_i32},
        {"UnityEngine.Rendering.SortingGroup::get_sortingLayerID", cam_zero_i32},
        {"UnityEngine.Rendering.SortingGroup::get_sortingLayerID_Injected", cam_zero_i32},
        {"UnityEngine.Rendering.SortingGroup::set_sortingLayerID", tr_noop},
        {"UnityEngine.Rendering.SortingGroup::set_sortingLayerID_Injected", tr_noop},
        {"UnityEngine.Rendering.SortingGroup::get_sortingOrder", cam_zero_i32},
        {"UnityEngine.Rendering.SortingGroup::get_sortingOrder_Injected", cam_zero_i32},
        {"UnityEngine.Rendering.SortingGroup::set_sortingOrder", tr_noop},
        {"UnityEngine.Rendering.SortingGroup::set_sortingOrder_Injected", tr_noop},
        {"UnityEngine.Rendering.SortingGroup::get_index", cam_zero_i32},
        {"UnityEngine.Rendering.SortingGroup::get_index_Injected", cam_zero_i32},
        {"UnityEngine.Rendering.SortingGroup::UpdateAllSortingGroups", tr_noop},
        {"UnityEngine.Sprite::get_pixelsPerUnit", sprite_get_ppu},
        {"UnityEngine.Sprite::get_pixelsPerUnit_Injected", sprite_get_ppu},
        {"UnityEngine.Sprite::CreateSprite_Injected", sprite_create_inj},
        {"UnityEngine.Sprite::get_rect_Injected", sprite_get_rect},
        {"UnityEngine.Sprite::GetTextureRect_Injected", sprite_get_rect},
        {"UnityEngine.Sprite::get_border_Injected", sprite_get_border},
        {"UnityEngine.Sprite::get_pivot_Injected", sprite_get_pivot},
        {"UnityEngine.Sprite::get_bounds", sprite_get_bounds},
        {"UnityEngine.Sprite::get_bounds_Injected", sprite_get_bounds},
        {"UnityEngine.Sprite::GetOuterUVs_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
                 Vec4 uvs{0.0f, 0.0f, 1.0f, 1.0f};
                 if (n && n->sprite_texture && n->sprite_texture->rt_width > 0 &&
                     n->sprite_texture->rt_height > 0 && n->sprite_rect.width > 0.0f &&
                     n->sprite_rect.height > 0.0f) {
                     const float tw = static_cast<float>(n->sprite_texture->rt_width);
                     const float th = static_cast<float>(n->sprite_texture->rt_height);
                     uvs.x = n->sprite_rect.x / tw;
                     uvs.y = n->sprite_rect.y / th;
                     uvs.z = (n->sprite_rect.x + n->sprite_rect.width) / tw;
                     uvs.w = (n->sprite_rect.y + n->sprite_rect.height) / th;
                 }
                 *static_cast<Vec4*>(argv[1].as.ptr) = uvs;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Sprite::GetInnerUVs_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
                 Vec4 uvs{0.0f, 0.0f, 1.0f, 1.0f};
                 if (n && n->sprite_texture && n->sprite_texture->rt_width > 0 &&
                     n->sprite_texture->rt_height > 0 && n->sprite_rect.width > 0.0f &&
                     n->sprite_rect.height > 0.0f) {
                     const float tw = static_cast<float>(n->sprite_texture->rt_width);
                     const float th = static_cast<float>(n->sprite_texture->rt_height);
                     uvs.x = (n->sprite_rect.x + n->sprite_border.x) / tw;
                     uvs.y = (n->sprite_rect.y + n->sprite_border.y) / th;
                     uvs.z = (n->sprite_rect.x + n->sprite_rect.width - n->sprite_border.z) / tw;
                     uvs.w = (n->sprite_rect.y + n->sprite_rect.height - n->sprite_border.w) / th;
                 }
                 *static_cast<Vec4*>(argv[1].as.ptr) = uvs;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Sprite::GetPadding_Injected",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 *static_cast<Vec4*>(argv[1].as.ptr) = Vec4{0.0f, 0.0f, 0.0f, 0.0f};
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Texture::get_texelSize_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
                 const float w = (n && n->rt_width > 0) ? static_cast<float>(n->rt_width) : 1.0f;
                 const float h_px = (n && n->rt_height > 0) ? static_cast<float>(n->rt_height) : 1.0f;
                 *static_cast<Vec2*>(argv[1].as.ptr) = Vec2{1.0f / w, 1.0f / h_px};
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Sprite::get_texture", sprite_get_texture_obj},
        {"UnityEngine.Sprite::get_texture_Injected", sprite_get_texture},
        {"UnityEngine.Sprite::get_associatedAlphaSplitTexture_Injected", null_ptr},
        {"UnityEngine.Sprite::get_associatedAlphaSplitTexture", null_obj},
        {"UnityEngine.Sprite::get_vertices", sprite_get_vertices},
        {"UnityEngine.Sprite::get_vertices_Injected", sprite_get_vertices},
        {"UnityEngine.Sprite::get_triangles", sprite_get_triangles},
        {"UnityEngine.Sprite::get_triangles_Injected", sprite_get_triangles},
        {"UnityEngine.Sprite::get_uv", sprite_get_uv},
        {"UnityEngine.Sprite::get_uv_Injected", sprite_get_uv},
        {"UnityEngine.Sprite::get_packed", rt_false},
        {"UnityEngine.Sprite::get_packed_Injected", rt_false},
        {"UnityEngine.Sprite::GetSecondaryTextureCount", cam_zero_i32},
        {"UnityEngine.Sprite::GetSecondaryTextureCount_Injected", cam_zero_i32},
        {"UnityEngine.Sprite::GetSecondaryTextures", cam_zero_i32},
        {"UnityEngine.Sprite::GetSecondaryTextures_Injected", cam_zero_i32},
        {"UnityEngine.QualitySettings::get_activeColorSpace", quality_active_color_space},
        {"UnityEngine.QualitySettings::GetQualityLevel", cam_zero_i32},
        {"UnityEngine.QualitySettings::SetQualityLevel", tr_noop},
        {"UnityEngine.QualitySettings::get_names",
         [](void*, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_OBJECT;
                 out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
             }
             if (h && h->vtable && h->vtable->create_string_array) {
                 const proscenia_utf8_view_t names[3] = {
                     {"Low", 3u},
                     {"Medium", 6u},
                     {"High", 4u},
                 };
                 proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
                 if (h->vtable->create_string_array(h, names, 3u, &arr, out_err) ==
                         PROSCENIA_SCRIPT_OK &&
                     out_res) {
                     out_res->as.obj = arr;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.QualitySettings::get_vSyncCount", cam_zero_i32},
        {"UnityEngine.QualitySettings::set_vSyncCount", tr_noop},
        {"UnityEngine.QualitySettings::get_antiAliasing", cam_zero_i32},
        {"UnityEngine.QualitySettings::set_antiAliasing", tr_noop},
        {"UnityEngine.QualitySettings::get_pixelLightCount", cam_zero_i32},
        {"UnityEngine.QualitySettings::set_pixelLightCount", tr_noop},
        {"UnityEngine.QualitySettings::get_shadowmaskMode", cam_zero_i32},
        {"UnityEngine.QualitySettings::get_lodBias",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = 1.0f; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.QualitySettings::get_maximumLODLevel", cam_zero_i32},
        {"UnityEngine.QualitySettings::set_enableLODCrossFade", tr_noop},
        {"UnityEngine.QualitySettings::get_billboardsFaceCameraPosition", rt_false},
        {"UnityEngine.TextCore.LowLevel.FontEngine::LoadFontFace_With_Size_and_FaceIndex_FromFont_Internal",
         font_engine_load_size_arg1},
        {"UnityEngine.TextCore.LowLevel.FontEngine::LoadFontFace_With_Size_and_FaceIndex_FromFont_Internal_Injected",
         font_engine_load_size_arg1},
        {"UnityEngine.TextCore.LowLevel.FontEngine::LoadFontFace_With_Size_FromFont_Internal",
         font_engine_load_size_arg1},
        {"UnityEngine.TextCore.LowLevel.FontEngine::LoadFontFace_With_Size_FromFont_Internal_Injected",
         font_engine_load_size_arg1},
        {"UnityEngine.TextCore.LowLevel.FontEngine::LoadFontFace_With_Size_by_FamilyName_and_StyleName_Internal",
         font_engine_load_size_arg2},
        {"UnityEngine.TextCore.LowLevel.FontEngine::LoadFontFace_With_Size_by_FamilyName_and_StyleName_Internal_Injected",
         font_engine_load_size_arg2},
        {"UnityEngine.TextCore.LowLevel.FontEngine::LoadFontFace_With_Size_Internal",
         font_engine_load_size_arg1},
        {"UnityEngine.TextCore.LowLevel.FontEngine::LoadFontFace_With_Size_Internal_Injected",
         font_engine_load_size_arg1},
        {"UnityEngine.TextCore.LowLevel.FontEngine::SetFaceSize", font_engine_set_face_size},
        {"UnityEngine.TextCore.LowLevel.FontEngine::SetFaceSize_Injected",
         font_engine_set_face_size},
        {"UnityEngine.TextCore.LowLevel.FontEngine::LoadFontFace_Internal", font_engine_ok},
        {"UnityEngine.TextCore.LowLevel.FontEngine::LoadFontFace_Internal_Injected", font_engine_ok},
        {"UnityEngine.TextCore.LowLevel.FontEngine::InitializeFontEngine_Internal", font_engine_ok},
        {"UnityEngine.TextCore.LowLevel.FontEngine::DestroyFontEngine_Internal", font_engine_ok},
        {"UnityEngine.TextCore.LowLevel.FontEngine::UnloadFontFace_Internal", font_engine_ok},
        {"UnityEngine.TextCore.LowLevel.FontEngine::UnloadAllFontFaces_Internal", font_engine_ok},
        {"UnityEngine.TextCore.LowLevel.FontEngine::GetGlyphIndex", font_engine_get_glyph_index},
        {"UnityEngine.TextCore.LowLevel.FontEngine::TryGetGlyphIndex",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             const uint32_t cp = (argc >= 1) ? argv[0].as.u32 : 0u;
             const uint32_t gi = (cp >= 0x20u) ? cp : 0u;
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &gi, sizeof(gi));
             }
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_BOOL;
                 out_res->as.b = (gi != 0u) ? 1 : 0;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.TextCore.LowLevel.FontEngine::TryGetGlyphWithUnicodeValue_Internal",
         font_engine_try_get_glyph},
        {"UnityEngine.TextCore.LowLevel.FontEngine::TryGetGlyphWithUnicodeValue_Internal_Injected",
         font_engine_try_get_glyph},
        {"UnityEngine.TextCore.LowLevel.FontEngine::TryGetGlyphWithIndexValue_Internal",
         font_engine_try_get_glyph},
        {"UnityEngine.TextCore.LowLevel.FontEngine::TryGetGlyphWithIndexValue_Internal_Injected",
         font_engine_try_get_glyph},
        {"UnityEngine.TextCore.LowLevel.FontEngine::TryAddGlyphToTexture_Internal",
         font_engine_try_add_glyph},
        {"UnityEngine.TextCore.LowLevel.FontEngine::TryAddGlyphToTexture_Internal_Injected",
         font_engine_try_add_glyph},
        {"UnityEngine.TextCore.LowLevel.FontEngine::TryAddGlyphsToTexture_Internal",
         font_engine_try_add_glyphs},
        {"UnityEngine.TextCore.LowLevel.FontEngine::TryAddGlyphsToTexture_Internal_Injected",
         font_engine_try_add_glyphs},
        {"UnityEngine.TextCore.LowLevel.FontEngine::GetFaceInfo_Internal", font_engine_ok},
        {"UnityEngine.TextCore.LowLevel.FontEngine::GetFaceInfo_Internal_Injected", font_engine_ok},
        {"UnityEngine.TextCore.LowLevel.FontEngine::GetGlyphPairAdjustmentRecordsFromMarshallingArray",
         cam_zero_i32},
        {"UnityEngine.TextCore.LowLevel.FontEngine::GetGlyphPairAdjustmentRecordsFromMarshallingArray_Injected",
         cam_zero_i32},
        {"UnityEngine.TextCore.LowLevel.FontEngine::GetLigatureSubstitutionRecordsFromMarshallingArray",
         cam_zero_i32},
        {"UnityEngine.TextCore.LowLevel.FontEngine::GetLigatureSubstitutionRecordsFromMarshallingArray_Injected",
         cam_zero_i32},
        {"UnityEngine.TextCore.LowLevel.FontEngine::GetMarkToBaseAdjustmentRecordsFromMarshallingArray",
         cam_zero_i32},
        {"UnityEngine.TextCore.LowLevel.FontEngine::GetMarkToBaseAdjustmentRecordsFromMarshallingArray_Injected",
         cam_zero_i32},
        {"UnityEngine.TextCore.LowLevel.FontEngine::GetMarkToMarkAdjustmentRecordsFromMarshallingArray",
         cam_zero_i32},
        {"UnityEngine.TextCore.LowLevel.FontEngine::GetMarkToMarkAdjustmentRecordsFromMarshallingArray_Injected",
         cam_zero_i32},
        {"UnityEngine.TextCore.LowLevel.FontEngine::PopulatePairAdjustmentRecordMarshallingArray",
         font_engine_populate_zero},
        {"UnityEngine.TextCore.LowLevel.FontEngine::PopulatePairAdjustmentRecordMarshallingArray_Injected",
         font_engine_populate_zero},
        {"UnityEngine.TextCore.LowLevel.FontEngine::PopulatePairAdjustmentRecordMarshallingArray_from_GlyphIndexes",
         font_engine_populate_zero},
        {"UnityEngine.TextCore.LowLevel.FontEngine::PopulatePairAdjustmentRecordMarshallingArray_from_GlyphIndexes_Injected",
         font_engine_populate_zero},
        {"UnityEngine.TextCore.LowLevel.FontEngine::PopulatePairAdjustmentRecordMarshallingArray_from_KernTable",
         font_engine_populate_zero},
        {"UnityEngine.TextCore.LowLevel.FontEngine::PopulatePairAdjustmentRecordMarshallingArray_from_KernTable_Injected",
         font_engine_populate_zero},
        {"UnityEngine.TextCore.LowLevel.FontEngine::PopulateLigatureSubstitutionRecordMarshallingArray",
         font_engine_populate_zero},
        {"UnityEngine.TextCore.LowLevel.FontEngine::PopulateLigatureSubstitutionRecordMarshallingArray_Injected",
         font_engine_populate_zero},
        {"UnityEngine.TextCore.LowLevel.FontEngine::PopulateMarkToBaseAdjustmentRecordMarshallingArray",
         font_engine_populate_zero},
        {"UnityEngine.TextCore.LowLevel.FontEngine::PopulateMarkToBaseAdjustmentRecordMarshallingArray_Injected",
         font_engine_populate_zero},
        {"UnityEngine.TextCore.LowLevel.FontEngine::PopulateMarkToMarkAdjustmentRecordMarshallingArray",
         font_engine_populate_zero},
        {"UnityEngine.TextCore.LowLevel.FontEngine::PopulateMarkToMarkAdjustmentRecordMarshallingArray_Injected",
         font_engine_populate_zero},
        {"UnityEngine.TextCore.LowLevel.FontEngine::GetAllOpenTypeGPOSRelations",
         font_engine_populate_zero},
        {"UnityEngine.TextCore.LowLevel.FontEngine::GetAllOpenTypeGPOSRelations_Injected",
         font_engine_populate_zero},
        {"UnityEngine.TextCore.LowLevel.FontEngine::GetAllOpenTypeGSUBRelations",
         font_engine_populate_zero},
        {"UnityEngine.TextCore.LowLevel.FontEngine::GetAllOpenTypeGSUBRelations_Injected",
         font_engine_populate_zero},
        {"UnityEngine.TextCore.LowLevel.FontEngine::ResetAtlasTexture", tr_noop},
        {"UnityEngine.TextCore.LowLevel.FontEngine::ResetAtlasTexture_Injected", tr_noop},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetGraphicsFormat_Native_TextureFormat",
         gfx_tex_format},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetGraphicsFormat_Native_RenderTextureFormat",
         gfx_rt_format},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetRenderTextureFormat",
         cam_zero_i32},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetTextureFormat",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = 4; // TextureFormat.RGBA32
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetDepthStencilFormatFromBitsLegacy_Native",
         gfx_depth_from_bits},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetDepthBits",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             int32_t bits = 0;
             if (argc >= 1) {
                 const int32_t f = argv[0].as.i32;
                 if (f == 90) bits = 16;
                 else if (f == 91 || f == 92) bits = 24;
                 else if (f == 93 || f == 94) bits = 32;
             }
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = bits;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetStencilBits", cam_zero_i32},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetSRGBFormat",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = (argc >= 1 && argv[0].as.i32 == 8) ? 4 : (argc >= 1 ? argv[0].as.i32 : 4);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetLinearFormat",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = (argc >= 1 && argv[0].as.i32 == 4) ? 8 : (argc >= 1 ? argv[0].as.i32 : 8);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::HasAlphaChannel", rt_true},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsUNormFormat", rt_true},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsSNormFormat", rt_false},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsFloatFormat", rt_false},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsHalfFormat", rt_false},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsAlphaOnlyFormat", rt_false},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsSRGBFormat", gfx_is_srgb},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsDepthStencilFormat",
         gfx_is_depth_stencil},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsDepthFormat",
         gfx_is_depth_stencil},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsStencilFormat",
         app_get_is_editor},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsCrunchFormat", rt_false},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::CanDecompressFormat", rt_true},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsCompressedFormat", rt_false},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsCompressedFormat_Native_TextureFormat",
         gfx_is_compressed_tex_fmt},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsCompressedTextureFormat",
         gfx_is_compressed_tex_fmt},
        {"UnityEngine.Graphics::Internal_GetMaxDrawMeshInstanceCount", gfx_max_instances},
        {"UnityEngine.Graphics::get_activeTier", cam_zero_i32},
        {"UnityEngine.Graphics::set_activeTier", tr_noop},
        {"UnityEngine.RenderTexture::Internal_Create", rt_internal_create},
        {"UnityEngine.RenderTexture::GetTemporary_Internal", rt_get_temporary_obj},
        {"UnityEngine.RenderTexture::INTERNAL_CALL_GetTemporary_Internal", rt_get_temporary_obj},
        {"UnityEngine.RenderTexture::GetTemporary_Internal_Injected", rt_get_temporary_inj},
        {"UnityEngine.RenderTexture::ReleaseTemporary", rt_release_temp},
        {"UnityEngine.RenderTexture::ReleaseTemporary_Injected", rt_release_temp},
        {"UnityEngine.RenderTexture::set_width", rt_set_width},
        {"UnityEngine.RenderTexture::set_width_Injected", rt_set_width},
        {"UnityEngine.RenderTexture::get_width", rt_get_width},
        {"UnityEngine.RenderTexture::get_width_Injected", rt_get_width},
        {"UnityEngine.RenderTexture::set_height", rt_set_height},
        {"UnityEngine.RenderTexture::set_height_Injected", rt_set_height},
        {"UnityEngine.RenderTexture::get_height", rt_get_height},
        {"UnityEngine.RenderTexture::get_height_Injected", rt_get_height},
        {"UnityEngine.RenderTexture::set_format", rt_set_gfx_fmt},
        {"UnityEngine.RenderTexture::get_format", rt_get_gfx_fmt},
        {"UnityEngine.RenderTexture::set_graphicsFormat", rt_set_gfx_fmt},
        {"UnityEngine.RenderTexture::set_graphicsFormat_Injected", rt_set_gfx_fmt},
        {"UnityEngine.RenderTexture::get_graphicsFormat",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 const auto* nat = (self && argc >= 1)
                                       ? self->find_native(extract_native_ptr(h, argv[0]))
                                       : nullptr;
                 out_res->as.i32 =
                     (nat && nat->rt_graphics_format != 0) ? nat->rt_graphics_format : 8;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.RenderTexture::get_graphicsFormat_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 const auto* nat = (self && argc >= 1)
                                       ? self->find_native(extract_native_ptr(h, argv[0]))
                                       : nullptr;
                 out_res->as.i32 =
                     (nat && nat->rt_graphics_format != 0) ? nat->rt_graphics_format : 8;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.RenderTexture::GetColorFormat",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 const auto* nat = (self && argc >= 1)
                                       ? self->find_native(extract_native_ptr(h, argv[0]))
                                       : nullptr;
                 out_res->as.i32 =
                     (nat && nat->rt_graphics_format != 0) ? nat->rt_graphics_format : 8;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.RenderTexture::GetColorFormat_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 const auto* nat = (self && argc >= 1)
                                       ? self->find_native(extract_native_ptr(h, argv[0]))
                                       : nullptr;
                 out_res->as.i32 =
                     (nat && nat->rt_graphics_format != 0) ? nat->rt_graphics_format : 8;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.RenderTexture::SetColorFormat", rt_set_gfx_fmt},
        {"UnityEngine.RenderTexture::SetColorFormat_Injected", rt_set_gfx_fmt},
        {"UnityEngine.RenderTexture::set_depth", rt_set_depth_fmt},
        {"UnityEngine.RenderTexture::get_depth", rt_get_depth_fmt},
        {"UnityEngine.RenderTexture::get_depthStencilFormat", rt_get_depth_fmt},
        {"UnityEngine.RenderTexture::get_depthStencilFormat_Injected", rt_get_depth_fmt},
        {"UnityEngine.RenderTexture::set_depthStencilFormat", rt_set_depth_fmt},
        {"UnityEngine.RenderTexture::set_depthStencilFormat_Injected", rt_set_depth_fmt},
        {"UnityEngine.RenderTexture::get_sRGB", rt_false},
        {"UnityEngine.RenderTexture::get_sRGB_Injected", rt_false},
        {"UnityEngine.RenderTexture::get_useMipMap", rt_false},
        {"UnityEngine.RenderTexture::get_useMipMap_Injected", rt_false},
        {"UnityEngine.RenderTexture::get_autoGenerateMips", rt_false},
        {"UnityEngine.RenderTexture::get_autoGenerateMips_Injected", rt_false},
        {"UnityEngine.RenderTexture::get_antiAliasing", rt_true},
        {"UnityEngine.RenderTexture::get_antiAliasing_Injected", rt_true},
        {"UnityEngine.RenderTexture::SetMipMapCount_Injected", rt_set_mip_count},
        {"UnityEngine.RenderTexture::set_useMipMap", rt_noop},
        {"UnityEngine.RenderTexture::set_useMipMap_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_autoGenerateMips", rt_noop},
        {"UnityEngine.RenderTexture::set_autoGenerateMips_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_antiAliasing", rt_noop},
        {"UnityEngine.RenderTexture::set_antiAliasing_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_dimension", rt_noop},
        {"UnityEngine.RenderTexture::set_dimension_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_volumeDepth", rt_noop},
        {"UnityEngine.RenderTexture::set_volumeDepth_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_enableRandomWrite", rt_noop},
        {"UnityEngine.RenderTexture::set_enableRandomWrite_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_bindTextureMS", rt_noop},
        {"UnityEngine.RenderTexture::set_bindTextureMS_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_useDynamicScale", rt_noop},
        {"UnityEngine.RenderTexture::set_useDynamicScale_Injected", rt_noop},
        {"UnityEngine.RenderTexture::SetSRGBReadWrite", rt_noop},
        {"UnityEngine.RenderTexture::SetSRGBReadWrite_Injected", rt_noop},
        {"UnityEngine.RenderTexture::SetShadowSamplingMode_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_memorylessMode", rt_noop},
        {"UnityEngine.RenderTexture::set_memorylessMode_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_vrUsage", rt_noop},
        {"UnityEngine.RenderTexture::set_vrUsage_Injected", rt_noop},
        {"UnityEngine.RenderTexture::GetActive", rt_get_active},
        {"UnityEngine.RenderTexture::GetActive_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_PTR;
                 out_res->as.ptr = nullptr;
             }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || !h || !h->vtable->get_gc_handle_intptr || !self->active_rt_ptr_ ||
                 !out_res) {
                 return PROSCENIA_SCRIPT_OK;
             }
             if (const auto* rt = self->find_native(self->active_rt_ptr_);
                 rt && rt->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                 void* gc_ptr = nullptr;
                 if (h->vtable->get_gc_handle_intptr(h, rt->gc_handle, &gc_ptr) ==
                     PROSCENIA_SCRIPT_OK) {
                     out_res->as.ptr = gc_ptr;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.RenderTexture::SetActive", rt_set_active},
        {"UnityEngine.RenderTexture::SetActive_Injected", rt_set_active},
        {"UnityEngine.RenderTexture::Create", rt_true},
        {"UnityEngine.RenderTexture::Create_Injected", rt_true},
        {"UnityEngine.RenderTexture::Release", rt_release},
        {"UnityEngine.RenderTexture::Release_Injected", rt_release},
        {"UnityEngine.RenderTexture::IsCreated", rt_true},
        {"UnityEngine.RenderTexture::IsCreated_Injected", rt_true},
        {"UnityEngine.RenderTexture::DiscardContents", rt_noop},
        {"UnityEngine.RenderTexture::MarkRestoreExpected", rt_noop},
        {"UnityEngine.RenderTexture::GenerateMips", rt_noop},
        {"UnityEngine.RenderTexture::INTERNAL_CALL_SetRenderTextureDescriptor", rt_set_descriptor},
        {"UnityEngine.RenderTexture::SetRenderTextureDescriptor_Injected", rt_set_descriptor},
        {"UnityEngine.RenderTexture::INTERNAL_CALL_GetDescriptor", rt_get_descriptor},
        {"UnityEngine.RenderTexture::GetDescriptor_Injected", rt_get_descriptor},
        {"UnityEngine.RenderTexture::GetColorBuffer", rt_get_color_buf},
        {"UnityEngine.RenderTexture::GetColorBuffer_Injected", rt_get_color_buf},
        {"UnityEngine.RenderTexture::GetDepthBuffer", tr_noop},
        {"UnityEngine.RenderTexture::GetDepthBuffer_Injected", tr_noop},
        {"UnityEngine.Graphics::SetRenderTargetImpl", gfx_set_rt_impl},
        {"UnityEngine.Graphics::SetRenderTargetImpl_Injected", gfx_set_rt_impl},
        {"UnityEngine.GL::Begin", tr_noop},
        {"UnityEngine.GL::End", tr_noop},
        {"UnityEngine.GL::Vertex3", tr_noop},
        {"UnityEngine.GL::TexCoord2", tr_noop},
        {"UnityEngine.GL::Color_Injected", tr_noop},
        {"UnityEngine.Graphics::Internal_DrawMeshNow1_Injected", tr_noop},
        {"UnityEngine.Graphics::Internal_DrawMeshNow2_Injected", tr_noop},
        {"UnityEngine.Texture::set_filterMode", rt_noop},
        {"UnityEngine.Texture::set_filterMode_Injected", rt_noop},
        {"UnityEngine.Texture::get_filterMode", cam_zero_i32},
        {"UnityEngine.Texture::get_filterMode_Injected", cam_zero_i32},
        {"UnityEngine.Texture::set_wrapMode", rt_noop},
        {"UnityEngine.Texture::set_wrapMode_Injected", rt_noop},
        {"UnityEngine.Texture::get_wrapMode", cam_zero_i32},
        {"UnityEngine.Texture::get_wrapMode_Injected", cam_zero_i32},
        {"UnityEngine.Texture::get_currentTextureMemory", zero_u64},
        {"UnityEngine.Texture::get_wrapModeU_Injected", cam_zero_i32},
        {"UnityEngine.Texture::get_wrapModeV_Injected", cam_zero_i32},
        {"UnityEngine.Texture::get_wrapModeW_Injected", cam_zero_i32},
        {"UnityEngine.Texture::set_wrapModeU_Injected", rt_noop},
        {"UnityEngine.Texture::set_wrapModeV_Injected", rt_noop},
        {"UnityEngine.Texture::set_wrapModeW_Injected", rt_noop},
        {"UnityEngine.Texture::set_anisoLevel_Injected", rt_noop},
        {"UnityEngine.Texture::set_mipMapBias_Injected", rt_noop},
        {"UnityEngine.Texture::get_mipMapBias_Injected", shader_zero_f32},
        {"UnityEngine.Texture::get_width", rt_get_width},
        {"UnityEngine.Texture::get_width_Injected", rt_get_width},
        {"UnityEngine.Texture::get_height", rt_get_height},
        {"UnityEngine.Texture::get_height_Injected", rt_get_height},
        {"UnityEngine.Texture::GetDataWidth", rt_get_width},
        {"UnityEngine.Texture::GetDataWidth_Injected", rt_get_width},
        {"UnityEngine.Texture::GetDataHeight", rt_get_height},
        {"UnityEngine.Texture::GetDataHeight_Injected", rt_get_height},
        {"UnityEngine.Texture2D::GetWritableImageData", tex2d_get_writable_image_data},
        {"UnityEngine.Texture2D::GetRawImageDataSize", tex2d_get_raw_image_data_size},
        {"UnityEngine.Texture2D::GetRawTextureData", tex2d_get_raw_texture_data},
        {"UnityEngine.Texture2D::IsReadable", rt_true},
        {"UnityEngine.Texture2D::get_isReadable", rt_true},
        {"UnityEngine.Texture2D::get_isReadable_Injected", rt_true},
        {"UnityEngine.Texture::get_isReadable", rt_true},
        {"UnityEngine.Texture::get_isReadable_Injected", rt_true},
        {"UnityEngine.Texture::get_mipmapCount", rt_true},
        {"UnityEngine.Texture::get_mipmapCount_Injected", rt_true},
        {"UnityEngine.Texture::get_graphicsFormat", tex_get_graphics_format},
        {"UnityEngine.Texture::get_graphicsFormat_Injected", tex_get_graphics_format},
        {"UnityEngine.Texture2D::ReadPixelsImpl_Injected", tex2d_read_pixels},
        {"UnityEngine.Texture2D::ReadPixelsImpl", tex2d_read_pixels},
        {"UnityEngine.Texture2D::ResizeImpl", tex2d_reinitialize_impl},
        {"UnityEngine.Texture2D::ResizeImpl_Injected", tex2d_reinitialize_impl},
        {"UnityEngine.Texture2D::ResizeWithFormatImpl", tex2d_reinitialize_tex_fmt_impl},
        {"UnityEngine.Texture2D::ResizeWithFormatImpl_Injected", tex2d_reinitialize_tex_fmt_impl},
        {"UnityEngine.Texture2D::ReinitializeImpl", tex2d_reinitialize_impl},
        {"UnityEngine.Texture2D::ReinitializeImpl_Injected", tex2d_reinitialize_impl},
        {"UnityEngine.Texture2D::ReinitializeWithFormatImpl", tex2d_reinitialize_gfx_fmt_impl},
        {"UnityEngine.Texture2D::ReinitializeWithFormatImpl_Injected",
         tex2d_reinitialize_gfx_fmt_impl},
        {"UnityEngine.Texture2D::ReinitializeWithTextureFormatImpl",
         tex2d_reinitialize_tex_fmt_impl},
        {"UnityEngine.Texture2D::ReinitializeWithTextureFormatImpl_Injected",
         tex2d_reinitialize_tex_fmt_impl},
        {"UnityEngine.Texture2D::Internal_CreateImpl", tex2d_internal_create},
        {"UnityEngine.Texture2D::Internal_CreateImpl_Injected", tex2d_internal_create},
        {"UnityEngine.Texture2D::GetPixelImpl", tex2d_get_pixel},
        {"UnityEngine.Texture2D::GetPixelImpl_Injected", tex2d_get_pixel},
        {"UnityEngine.Texture2D::GetPixelBilinearImpl", tex2d_get_pixel_bilinear},
        {"UnityEngine.Texture2D::GetPixelBilinearImpl_Injected", tex2d_get_pixel_bilinear},
        {"UnityEngine.Texture2D::SetPixelImpl", tex2d_set_pixel},
        {"UnityEngine.Texture2D::SetPixelImpl_Injected", tex2d_set_pixel},
        {"UnityEngine.Texture2D::LoadRawTextureDataImplArray", tex2d_load_raw_array},
        {"UnityEngine.Texture2D::LoadRawTextureDataImplArray_Injected", tex2d_load_raw_array},
        {"UnityEngine.Texture2D::LoadRawTextureDataImpl", tex2d_load_raw_ptr},
        {"UnityEngine.Texture2D::LoadRawTextureDataImpl_Injected", tex2d_load_raw_ptr},
        {"UnityEngine.Texture2D::SetPixelsImpl", tex2d_set_pixels},
        {"UnityEngine.Texture2D::SetPixelsImpl_Injected", tex2d_set_pixels},
        {"UnityEngine.Texture2D::SetAllPixels32", tex2d_set_all_pixels32},
        {"UnityEngine.Texture2D::ApplyImpl", tex2d_apply},
        {"UnityEngine.Texture2D::ApplyImpl_Injected", tex2d_apply},
        {"UnityEngine.Texture2D::get_format", tex2d_get_format},
        {"UnityEngine.Texture2D::get_format_Injected", tex2d_get_format},
        {"UnityEngine.Texture2D::get_whiteTexture", tex2d_builtin_obj},
        {"UnityEngine.Texture2D::get_whiteTexture_Injected", tex2d_builtin},
        {"UnityEngine.Texture2D::get_blackTexture", tex2d_builtin_obj},
        {"UnityEngine.Texture2D::get_blackTexture_Injected", tex2d_builtin},
        {"UnityEngine.Texture2D::get_normalTexture", tex2d_builtin_obj},
        {"UnityEngine.Texture2D::get_normalTexture_Injected", tex2d_builtin},
        {"UnityEngine.Texture2D::get_linearGrayTexture", tex2d_builtin_obj},
        {"UnityEngine.Texture2D::get_linearGrayTexture_Injected", tex2d_builtin},
        {"UnityEngine.Texture2D::get_grayTexture", tex2d_builtin_obj},
        {"UnityEngine.Texture2D::get_grayTexture_Injected", tex2d_builtin},
        {"UnityEngine.Rendering.GraphicsSettings::get_INTERNAL_currentRenderPipeline",
         graphics_current_rp},
        {"UnityEngine.Rendering.GraphicsSettings::get_INTERNAL_currentRenderPipeline_Injected",
         graphics_current_rp_inj},
        {"UnityEngine.Rendering.GraphicsSettings::get_INTERNAL_defaultRenderPipeline",
         graphics_current_rp},
        {"UnityEngine.Rendering.GraphicsSettings::get_INTERNAL_defaultRenderPipeline_Injected",
         graphics_current_rp_inj},
        {"UnityEngine.Rendering.GraphicsSettings::Internal_GetSettingsForRenderPipeline_Injected",
         graphics_global_settings},
        {"UnityEngine.Rendering.GraphicsSettings::HasShaderDefine", app_get_is_editor},
        {"UnityEngine.Rendering.GraphicsSettings::set_lightsUseLinearIntensity", tr_noop},
        {"UnityEngine.Rendering.GraphicsSettings::set_useScriptableRenderPipelineBatching",
         tr_noop},
        {"UnityEngine.Rendering.GraphicsSettings::get_useScriptableRenderPipelineBatching",
         app_get_is_editor},
        {"UnityEngine.Shader::Find", shader_find},
        {"UnityEngine.Shader::TagToID", shader_name_to_id},
        {"UnityEngine.Shader::TagToID_Injected", shader_name_to_id},
        {"UnityEngine.Shader::PropertyToID", shader_name_to_id},
        {"UnityEngine.Shader::PropertyToID_Injected", shader_name_to_id},
        {"UnityEngine.Shader::EnableKeyword_Injected", tr_noop},
        {"UnityEngine.Shader::DisableKeyword_Injected", tr_noop},
        {"UnityEngine.Shader::SetGlobalFloatImpl",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_I32 &&
                 argv[1].kind == PROSCENIA_VAL_F32) {
                 imm_gfx_states()[self].global_floats[argv[0].as.i32] = argv[1].as.f32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Shader::SetGlobalIntImpl", tr_noop},
        {"UnityEngine.Shader::SetGlobalVectorImpl_Injected", tr_noop},
        {"UnityEngine.Shader::SetGlobalColorImpl_Injected", tr_noop},
        {"UnityEngine.Shader::SetGlobalMatrixImpl_Injected", tr_noop},
        {"UnityEngine.Shader::SetGlobalTextureImpl_Injected", tr_noop},
        {"UnityEngine.Shader::GetGlobalFloatImpl",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             float v = 0.0f;
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_I32) {
                 auto it = imm_gfx_states().find(self);
                 if (it != imm_gfx_states().end()) {
                     if (auto fit = it->second.global_floats.find(argv[0].as.i32);
                         fit != it->second.global_floats.end()) {
                         v = fit->second;
                     }
                 }
             }
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_F32;
                 out_res->as.f32 = v;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Shader::GetGlobalIntImpl", cam_zero_i32},
        {"UnityEngine.Shader::get_isSupported_Injected", rt_true},
        {"UnityEngine.Shader::get_passCount_Injected", rt_true},
        {"UnityEngine.Shader::GetPropertyCount_Injected", cam_zero_i32},
        {"UnityEngine.MaterialPropertyBlock::CreateImpl", mpb_create_impl},
        {"UnityEngine.MaterialPropertyBlock::DestroyImpl", mpb_destroy_impl},
        {"UnityEngine.MaterialPropertyBlock::Clear", mpb_clear},
        {"UnityEngine.MaterialPropertyBlock::Clear_Injected", mpb_clear},
        {"UnityEngine.MaterialPropertyBlock::SetFloatImpl", mpb_set_float},
        {"UnityEngine.MaterialPropertyBlock::SetFloatImpl_Injected", mpb_set_float},
        {"UnityEngine.MaterialPropertyBlock::SetIntImpl", mpb_set_int},
        {"UnityEngine.MaterialPropertyBlock::SetIntImpl_Injected", mpb_set_int},
        {"UnityEngine.MaterialPropertyBlock::SetVectorImpl", mpb_set_color},
        {"UnityEngine.MaterialPropertyBlock::SetVectorImpl_Injected", mpb_set_color},
        {"UnityEngine.MaterialPropertyBlock::SetColorImpl", mpb_set_color},
        {"UnityEngine.MaterialPropertyBlock::SetColorImpl_Injected", mpb_set_color},
        {"UnityEngine.MaterialPropertyBlock::SetMatrixImpl", tr_noop},
        {"UnityEngine.MaterialPropertyBlock::SetMatrixImpl_Injected", tr_noop},
        {"UnityEngine.MaterialPropertyBlock::SetTextureImpl", mpb_set_texture},
        {"UnityEngine.MaterialPropertyBlock::SetTextureImpl_Injected", mpb_set_texture},
        {"UnityEngine.Material::CreateWithShader", mat_create},
        {"UnityEngine.Material::CreateWithShader_Injected", mat_create},
        {"UnityEngine.Material::CreateWithMaterial", mat_create},
        {"UnityEngine.Material::CreateWithMaterial_Injected", mat_create},
        {"UnityEngine.Material::CreateWithString", mat_create},
        {"UnityEngine.Material::CreateWithString_Injected", mat_create},
        {"UnityEngine.Material::SetFloatImpl", mat_set_float},
        {"UnityEngine.Material::SetFloatImpl_Injected", mat_set_float},
        {"UnityEngine.Material::SetIntImpl", mat_set_int},
        {"UnityEngine.Material::SetIntImpl_Injected", mat_set_int},
        {"UnityEngine.Material::SetVectorImpl", mat_set_color},
        {"UnityEngine.Material::SetVectorImpl_Injected", mat_set_color},
        {"UnityEngine.Material::SetColorImpl", mat_set_color},
        {"UnityEngine.Material::SetColorImpl_Injected", mat_set_color},
        {"UnityEngine.Material::SetMatrixImpl", tr_noop},
        {"UnityEngine.Material::SetMatrixImpl_Injected", tr_noop},
        {"UnityEngine.Material::SetTextureImpl", mat_set_texture},
        {"UnityEngine.Material::SetTextureImpl_Injected", mat_set_texture},
        {"UnityEngine.Material::SetTextureOffsetImpl", mat_set_offset},
        {"UnityEngine.Material::SetTextureOffsetImpl_Injected", mat_set_offset},
        {"UnityEngine.Material::SetTextureScaleImpl", mat_set_scale},
        {"UnityEngine.Material::SetTextureScaleImpl_Injected", mat_set_scale},
        {"UnityEngine.Material::GetTextureOffsetImpl", mat_get_offset},
        {"UnityEngine.Material::GetTextureOffsetImpl_Injected", mat_get_offset},
        {"UnityEngine.Material::GetTextureScaleImpl", mat_get_scale},
        {"UnityEngine.Material::GetTextureScaleImpl_Injected", mat_get_scale},
        {"UnityEngine.Material::GetTextureScaleAndOffsetImpl", mat_get_scale_and_offset},
        {"UnityEngine.Material::GetTextureScaleAndOffsetImpl_Injected", mat_get_scale_and_offset},
        {"UnityEngine.Material::GetColorImpl", mat_get_color},
        {"UnityEngine.Material::GetColorImpl_Injected", mat_get_color},
        {"UnityEngine.Material::GetVectorImpl", mat_get_color},
        {"UnityEngine.Material::GetVectorImpl_Injected", mat_get_color},
        {"UnityEngine.Material::GetFloatImpl", mat_get_float},
        {"UnityEngine.Material::GetFloatImpl_Injected", mat_get_float},
        {"UnityEngine.Material::GetIntImpl", mat_get_int},
        {"UnityEngine.Material::GetIntImpl_Injected", mat_get_int},
        {"UnityEngine.Material::GetTextureImpl", mat_get_texture_obj},
        {"UnityEngine.Material::GetTextureImpl_Injected", mat_get_texture},
        {"UnityEngine.Material::GetFirstPropertyNameIdByAttribute", mat_minus_one_i32},
        {"UnityEngine.Material::GetFirstPropertyNameIdByAttribute_Injected", mat_minus_one_i32},
        {"UnityEngine.Material::EnableKeyword", tr_noop},
        {"UnityEngine.Material::EnableKeyword_Injected", tr_noop},
        {"UnityEngine.Material::DisableKeyword", tr_noop},
        {"UnityEngine.Material::DisableKeyword_Injected", tr_noop},
        {"UnityEngine.Material::IsKeywordEnabled", app_get_is_editor},
        {"UnityEngine.Material::IsKeywordEnabled_Injected", app_get_is_editor},
        {"UnityEngine.Material::get_shaderKeywords", mat_get_keywords},
        {"UnityEngine.Material::set_shaderKeywords", tr_noop},
        {"UnityEngine.Material::GetShaderKeywords", mat_get_keywords},
        {"UnityEngine.Material::GetShaderKeywords_Injected", mat_get_keywords},
        {"UnityEngine.Material::SetShaderKeywords", tr_noop},
        {"UnityEngine.Material::SetShaderKeywords_Injected", tr_noop},
        {"UnityEngine.Material::set_renderQueue", tr_noop},
        {"UnityEngine.Material::set_renderQueue_Injected", tr_noop},
        {"UnityEngine.Material::get_renderQueue", cam_zero_i32},
        {"UnityEngine.Material::get_renderQueue_Injected", cam_zero_i32},
        {"UnityEngine.Material::set_shader", tr_noop},
        {"UnityEngine.Material::set_shader_Injected", tr_noop},
        {"UnityEngine.Material::HasPropertyImpl_Injected", mat_has_property},
        {"UnityEngine.Material::HasPropertyImpl", mat_has_property},
        {"UnityEngine.Material::HasProperty", mat_has_property},
        {"UnityEngine.Material::HasProperty_Injected", mat_has_property},
        {"UnityEngine.Material::SetPass", mat_set_pass},
        {"UnityEngine.Material::SetPass_Injected", mat_set_pass},
        {"UnityEngine.Material::get_passCount",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = 1;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Material::get_passCount_Injected",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = 1;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Material::FindPass", mat_minus_one_i32},
        {"UnityEngine.Material::FindPass_Injected", mat_minus_one_i32},
        {"UnityEngine.Texture2DArray::get_allSlices", mat_minus_one_i32},
        {"UnityEngine.Material::CopyPropertiesFromMaterial", tr_noop},
        {"UnityEngine.Material::CopyPropertiesFromMaterial_Injected", tr_noop},
        {"UnityEngine.Material::CopyMatchingPropertiesFromMaterial", tr_noop},
        {"UnityEngine.Material::CopyMatchingPropertiesFromMaterial_Injected", tr_noop},
        {"UnityEngine.Material::ComputeCRC", mat_compute_crc},
        {"UnityEngine.Material::ComputeCRC_Injected", mat_compute_crc},
        {"UnityEngine.Graphics::get_minOpenGLESVersion", gfx_min_gles_version},
        {"UnityEngine.Graphics::Internal_SetRTSimple_Injected", gfx_set_rt_simple},
        {"UnityEngine.Graphics::Internal_SetRTSimple", gfx_set_rt_simple},
        {"UnityEngine.Graphics::Blit2", gfx_blit_simple},
        {"UnityEngine.Graphics::Blit2_Injected", gfx_blit_simple},
        {"UnityEngine.Graphics::Blit3", gfx_blit_simple},
        {"UnityEngine.Graphics::Blit3_Injected", gfx_blit_simple},
        {"UnityEngine.Graphics::Blit4", gfx_blit_scale_off},
        {"UnityEngine.Graphics::Blit4_Injected", gfx_blit_scale_off},
        {"UnityEngine.Graphics::Internal_BlitMaterial5", gfx_blit_material},
        {"UnityEngine.Graphics::Internal_BlitMaterial5_Injected", gfx_blit_material},
        {"UnityEngine.Graphics::Internal_BlitMaterial6", gfx_blit_material},
        {"UnityEngine.Graphics::Internal_BlitMaterial6_Injected", gfx_blit_material},
        {"UnityEngine.Graphics::Internal_BlitMultiTap4_Injected", tr_noop},
        {"UnityEngine.Graphics::Internal_DrawMesh", gfx_draw_mesh},
        {"UnityEngine.Graphics::Internal_DrawMesh_Injected", gfx_draw_mesh},
        {"UnityEngine.Graphics::Internal_DrawMeshNow1_Injected", gfx_draw_mesh_now1},
        {"UnityEngine.Graphics::Internal_DrawMeshNow2_Injected", gfx_draw_mesh_now2},
        {"UnityEngine.Graphics::CopyTexture_Slice", gfx_copy_tex_slice},
        {"UnityEngine.Graphics::CopyTexture_Slice_Injected", gfx_copy_tex_slice},
        {"UnityEngine.GL::GLClear_Injected", gl_clear},
        {"UnityEngine.GL::GLClear", gl_clear},
        {"UnityEngine.GL::PushMatrix", gl_push_matrix},
        {"UnityEngine.GL::PopMatrix", gl_pop_matrix},
        {"UnityEngine.GL::LoadOrtho", gl_load_ortho},
        {"UnityEngine.GL::LoadPixelMatrix", gl_load_pixel_mat},
        {"UnityEngine.GL::GLLoadPixelMatrixScript", gl_load_pixel_mat},
        {"UnityEngine.GL::LoadProjectionMatrix_Injected", gl_load_proj},
        {"UnityEngine.GL::SetViewMatrix_Injected", gl_set_view},
        {"UnityEngine.GL::Viewport_Injected", tr_noop},
        {"UnityEngine.GL::Flush", tr_noop},
        {"UnityEngine.GL::InvalidateState", tr_noop},
        {"UnityEngine.GL::ImmediateColor",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 4) {
                 imm_gfx_states()[self].gl_cur_col =
                     Color{argv[0].as.f32, argv[1].as.f32, argv[2].as.f32, argv[3].as.f32};
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.GL::Begin", gl_begin},
        {"UnityEngine.GL::End", gl_end},
        {"UnityEngine.GL::Vertex3", gl_vertex3},
        {"UnityEngine.GL::Vertex", gl_vertex_vec},
        {"UnityEngine.GL::TexCoord2", gl_texcoord2},
        {"UnityEngine.GL::TexCoord3", gl_texcoord2},
        {"UnityEngine.GL::TexCoord", gl_texcoord_vec},
        {"UnityEngine.GL::MultiTexCoord2", tr_noop},
        {"UnityEngine.GL::MultiTexCoord3", tr_noop},
        {"UnityEngine.GL::Color", gl_color_vec},
        {"UnityEngine.GL::MultMatrix_Injected", gl_mult_mat},
        {"UnityEngine.Rendering.CommandBuffer::InitBuffer",
         [](void* ud, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_PTR;
                 out_res->as.ptr = (self && h) ? self->attach_native(h, PROSCENIA_VM_HANDLE_NULL,
                                                                     0, "CommandBuffer")
                                               : nullptr;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rendering.CommandBuffer::ReleaseBuffer_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::Clear_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::set_name_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::get_name_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::BeginSample_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::EndSample_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::BeginSample", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::EndSample", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::ValidateAgainstExecutionFlags", rt_true},
        {"UnityEngine.Rendering.CommandBuffer::ValidateAgainstExecutionFlags_Injected", rt_true},
        {"UnityEngine.Rendering.CommandBuffer::SetRenderTargetSingle_Internal", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetRenderTargetSingle_Internal_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetRenderTargetColorDepth_Internal", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetRenderTargetColorDepth_Internal_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetRenderTargetMulti_Internal", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetRenderTargetMulti_Internal_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::ClearRenderTarget", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::ClearRenderTarget_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::ClearRenderTargetSingle_Internal", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::ClearRenderTargetSingle_Internal_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::ClearRenderTargetMultiple_Internal", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::ClearRenderTargetMultiple_Internal_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetViewProjectionMatrices", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetViewProjectionMatrices_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetViewport", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetViewport_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::EnableScissorRect", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::EnableScissorRect_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::DisableScissorRect", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::DisableScissorRect_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetGlobalFloat", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetGlobalFloat_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetGlobalInt", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetGlobalInt_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetGlobalVector", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetGlobalVector_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetGlobalColor", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetGlobalColor_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetGlobalMatrix", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetGlobalMatrix_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetGlobalTexture_Impl", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::SetGlobalTexture_Impl_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::Internal_DrawMesh", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::Internal_DrawMesh_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::Internal_DrawRenderer", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::Internal_DrawRenderer_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::Blit_Identifier", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::Blit_Identifier_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::Blit_Texture", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::Blit_Texture_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::GetTemporaryRT", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::GetTemporaryRT_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::GetTemporaryRTWithDescriptor", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::GetTemporaryRTWithDescriptor_Injected", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::ReleaseTemporaryRT", tr_noop},
        {"UnityEngine.Rendering.CommandBuffer::ReleaseTemporaryRT_Injected", tr_noop},
        {"UnityEngine.Graphics::ExecuteCommandBuffer", tr_noop},
        {"UnityEngine.Graphics::ExecuteCommandBuffer_Injected", tr_noop},
        {"UnityEngine.ColorUtility::DoTryParseHtmlColor_Injected",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             bool ok = false;
             uint8_t rgba[4] = {0, 0, 0, 255};
             if (argc >= 2) {
                 const std::string raw = uwr_read_span_or_str(argv[0]);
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
                             if (v < 0) { ok = false; break; }
                             rgba[i] = static_cast<uint8_t>((v << 4) | v);
                         }
                         if (n == 3u) rgba[3] = 255u;
                     } else if (n == 6u || n == 8u) {
                         ok = true;
                         for (size_t i = 0; i < n / 2u; ++i) {
                             const int hi = hex_val(raw[1u + i * 2u]);
                             const int lo = hex_val(raw[2u + i * 2u]);
                             if (hi < 0 || lo < 0) { ok = false; break; }
                             rgba[i] = static_cast<uint8_t>((hi << 4) | lo);
                         }
                         if (n == 6u) rgba[3] = 255u;
                     }
                 } else {
                     const std::string lo = ab_lower_ascii(raw);
                     static const struct { const char* name; uint8_t r, g, b, a; } kNamed[] = {
                         {"red", 255, 0, 0, 255},       {"cyan", 0, 255, 255, 255},
                         {"blue", 0, 0, 255, 255},      {"darkblue", 0, 0, 160, 255},
                         {"lightblue", 173, 216, 230, 255}, {"purple", 128, 0, 128, 255},
                         {"yellow", 255, 255, 0, 255},  {"lime", 0, 255, 0, 255},
                         {"fuchsia", 255, 0, 255, 255}, {"magenta", 255, 0, 255, 255},
                         {"white", 255, 255, 255, 255}, {"silver", 192, 192, 192, 255},
                         {"grey", 128, 128, 128, 255},  {"gray", 128, 128, 128, 255},
                         {"black", 0, 0, 0, 255},       {"orange", 255, 165, 0, 255},
                         {"brown", 165, 42, 42, 255},   {"maroon", 128, 0, 0, 255},
                         {"green", 0, 128, 0, 255},     {"olive", 128, 128, 0, 255},
                         {"navy", 0, 0, 128, 255},      {"teal", 0, 128, 128, 255},
                         {"aqua", 0, 255, 255, 255},    {"clear", 0, 0, 0, 0},
                     };
                     for (const auto& e : kNamed) {
                         if (lo == e.name) {
                             rgba[0] = e.r; rgba[1] = e.g; rgba[2] = e.b; rgba[3] = e.a;
                             ok = true;
                             break;
                         }
                     }
                 }
                 if (ok && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                     std::memcpy(argv[1].as.ptr, rgba, 4u);
                 }
             }
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_BOOL;
                 out_res->as.b = ok ? 1 : 0;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Gradient::Init",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_PTR;
                 out_res->as.ptr = new NativeGradient{};
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Gradient::Cleanup",
         [](void*, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             void* ptr = (argc >= 1) ? extract_native_ptr(h, argv[0]) : nullptr;
             delete static_cast<NativeGradient*>(ptr);
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Gradient::Cleanup_Injected",
         [](void*, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             void* ptr = (argc >= 1) ? extract_native_ptr(h, argv[0]) : nullptr;
             delete static_cast<NativeGradient*>(ptr);
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Gradient::Internal_Equals_Injected", rt_false},
        {"UnityEngine.Gradient::Evaluate_Injected",
         [](void*, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                 void* ptr = extract_native_ptr(h, argv[0]);
                 const float t = (argv[1].kind == PROSCENIA_VAL_F32) ? argv[1].as.f32 : 0.0f;
                 const Color c =
                     ptr ? eval_gradient(*static_cast<const NativeGradient*>(ptr), t)
                         : Color{1.0f, 1.0f, 1.0f, 1.0f};
                 const float rgba[4] = {c.r, c.g, c.b, c.a};
                 std::memcpy(argv[2].as.ptr, rgba, sizeof(rgba));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rendering.SplashScreen::get_isFinished", rt_true},
        {"UnityEngine.Rendering.SplashScreen::Stop", tr_noop},
        {"UnityEngine.NoAllocHelpers::ExtractArrayFromList", noalloc_extract_array},
        {"UnityEngine.NoAllocHelpers::ExtractArrayFromListT", noalloc_extract_array},
        {"UnityEngine.NoAllocHelpers::Internal_ResizeList", tr_noop},
        {"UnityEngine.Mesh::Internal_Create", mesh_internal_create},
        {"UnityEngine.Mesh::ClearImpl", mesh_clear},
        {"UnityEngine.Mesh::ClearImpl_Injected", mesh_clear},
        {"UnityEngine.Mesh::MarkDynamicImpl", tr_noop},
        {"UnityEngine.Mesh::MarkDynamicImpl_Injected", tr_noop},
        {"UnityEngine.Mesh::SetArrayForChannelImpl", mesh_set_channel},
        {"UnityEngine.Mesh::SetArrayForChannelImpl_Injected", mesh_set_channel},
        {"UnityEngine.Mesh::SetSizedArrayForChannelImpl", mesh_set_channel},
        {"UnityEngine.Mesh::SetSizedArrayForChannelImpl_Injected", mesh_set_channel},
        {"UnityEngine.Mesh::GetArrayFromChannelImpl", mesh_get_channel},
        {"UnityEngine.Mesh::GetArrayFromChannelImpl_Injected", mesh_get_channel},
        {"UnityEngine.Mesh::SetIndicesImpl", mesh_set_indices},
        {"UnityEngine.Mesh::SetIndicesImpl_Injected", mesh_set_indices},
        {"UnityEngine.Mesh::RecalculateBoundsImpl", tr_noop},
        {"UnityEngine.Mesh::RecalculateBoundsImpl_Injected", tr_noop},
        {"UnityEngine.Mesh::SetSubMeshCount", tr_noop},
        {"UnityEngine.Mesh::SetSubMeshCount_Injected", tr_noop},
        {"UnityEngine.Mesh::get_subMeshCount", mesh_one_i32},
        {"UnityEngine.Mesh::get_subMeshCount_Injected", mesh_one_i32},
        {"UnityEngine.Mesh::set_subMeshCount", tr_noop},
        {"UnityEngine.Mesh::set_subMeshCount_Injected", tr_noop},
        {"UnityEngine.Mesh::SetSubMesh", mesh_set_submesh},
        {"UnityEngine.Mesh::SetSubMesh_Injected", mesh_set_submesh},
        {"UnityEngine.Mesh::PrintErrorCantAccessChannel", tr_noop},
        {"UnityEngine.SortingLayer::GetLayerValueFromID",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 =
                     (argc >= 1 && argv[0].kind == PROSCENIA_VAL_I32) ? argv[0].as.i32 : 0;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Mesh::RecalculateBoundsImpl_Injected", tr_noop},
        {"UnityEngine.Mesh::set_bounds_Injected", tr_noop},
        {"UnityEngine.Mesh::get_bounds", mesh_get_bounds_fn},
        {"UnityEngine.Mesh::get_bounds_Injected", mesh_get_bounds_fn},
        {"UnityEngine.Mesh::get_vertexCount", mesh_get_vcount},
        {"UnityEngine.Mesh::get_vertexCount_Injected", mesh_get_vcount},
        {"UnityEngine.Mesh::HasVertexAttribute", mesh_has_vertex_attr},
        {"UnityEngine.Mesh::HasVertexAttribute_Injected", mesh_has_vertex_attr},
        {"UnityEngine.Mesh::get_canAccess_Injected", rt_true},
        {"UnityEngine.Mesh::get_indexFormat", mesh_get_index_format},
        {"UnityEngine.Mesh::get_indexFormat_Injected", mesh_get_index_format},
        {"UnityEngine.Mesh::set_indexFormat", mesh_set_index_format},
        {"UnityEngine.Mesh::set_indexFormat_Injected", mesh_set_index_format},
        {"UnityEngine.Mesh::GetIndexCountImpl", mesh_get_icount},
        {"UnityEngine.Mesh::GetIndexCountImpl_Injected", mesh_get_icount},
        {"UnityEngine.Mesh::UploadMeshDataImpl", tr_noop},
        {"UnityEngine.Mesh::UploadMeshDataImpl_Injected", tr_noop},
        {"UnityEngine.Mesh::SetVertexBufferParamsFromArray", mesh_set_vertex_buffer_params},
        {"UnityEngine.Mesh::SetVertexBufferParamsFromArray_Injected", mesh_set_vertex_buffer_params},
        {"UnityEngine.Mesh::InternalSetVertexBufferData", mesh_set_vertex_buffer_data},
        {"UnityEngine.Mesh::InternalSetVertexBufferData_Injected", mesh_set_vertex_buffer_data},
        {"UnityEngine.Mesh::InternalSetVertexBufferDataFromArray", mesh_set_vertex_buffer_data},
        {"UnityEngine.Mesh::InternalSetVertexBufferDataFromArray_Injected",
         mesh_set_vertex_buffer_data},
        {"UnityEngine.Mesh::InternalSetIndexBufferData", mesh_set_index_buffer_data},
        {"UnityEngine.Mesh::InternalSetIndexBufferData_Injected", mesh_set_index_buffer_data},
        {"UnityEngine.Mesh::InternalSetIndexBufferDataFromArray", mesh_set_index_buffer_data},
        {"UnityEngine.Mesh::InternalSetIndexBufferDataFromArray_Injected",
         mesh_set_index_buffer_data},
        {"UnityEngine.Mesh::SetIndexBufferParams", mesh_set_index_buffer_params},
        {"UnityEngine.Mesh::SetIndexBufferParams_Injected", mesh_set_index_buffer_params},
        {"UnityEngine.Mesh::get_canAccess", rt_true},
        {"UnityEngine.MeshFilter::set_sharedMesh", mf_set_mesh},
        {"UnityEngine.MeshFilter::set_sharedMesh_Injected", mf_set_mesh},
        {"UnityEngine.MeshFilter::get_sharedMesh", mf_get_mesh_obj},
        {"UnityEngine.MeshFilter::get_sharedMesh_Injected", mf_get_mesh},
        {"UnityEngine.MeshFilter::set_mesh", mf_set_mesh},
        {"UnityEngine.MeshFilter::set_mesh_Injected", mf_set_mesh},
        {"UnityEngine.MeshFilter::get_mesh", mf_get_unique_mesh_obj},
        {"UnityEngine.MeshFilter::get_mesh_Injected", mf_get_unique_mesh},
        {"UnityEngine.Renderer::set_sharedMaterial", rend_set_material},
        {"UnityEngine.Renderer::set_sharedMaterial_Injected", rend_set_material},
        {"UnityEngine.Renderer::get_sharedMaterial", rend_get_material_obj},
        {"UnityEngine.Renderer::get_sharedMaterial_Injected", rend_get_material},
        {"UnityEngine.Renderer::SetMaterialArray", rend_set_material_array},
        {"UnityEngine.Renderer::SetMaterialArray_Injected", rend_set_material_array},
        {"UnityEngine.Renderer::SetMaterial", rend_set_material},
        {"UnityEngine.Renderer::SetMaterial_Injected", rend_set_material},
        {"UnityEngine.Renderer::GetMaterial", rend_get_material_obj},
        {"UnityEngine.Renderer::GetMaterial_Injected", rend_get_material},
        {"UnityEngine.Renderer::GetSharedMaterial", rend_get_material_obj},
        {"UnityEngine.Renderer::GetSharedMaterial_Injected", rend_get_material},
        {"UnityEngine.Renderer::GetMaterialArray", rend_get_material_array},
        {"UnityEngine.Renderer::GetMaterialArray_Injected", rend_get_material_array},
        {"UnityEngine.Renderer::GetSharedMaterialArray", rend_get_material_array},
        {"UnityEngine.Renderer::GetSharedMaterialArray_Injected", rend_get_material_array},
        {"UnityEngine.Renderer::set_allowOcclusionWhenDynamic_Injected", tr_noop},
        {"UnityEngine.Renderer::set_material", rend_set_material},
        {"UnityEngine.Renderer::set_material_Injected", rend_set_material},
        {"UnityEngine.Renderer::get_material", rend_get_material_obj},
        {"UnityEngine.Renderer::get_material_Injected", rend_get_material},
        {"UnityEngine.Renderer::set_sortingOrder", rend_set_sort_order},
        {"UnityEngine.Renderer::set_sortingOrder_Injected", rend_set_sort_order},
        {"UnityEngine.Renderer::get_sortingOrder", rend_get_sort_order},
        {"UnityEngine.Renderer::get_sortingOrder_Injected", rend_get_sort_order},
        {"UnityEngine.Renderer::set_sortingLayerID", rend_set_sort_layer},
        {"UnityEngine.Renderer::set_sortingLayerID_Injected", rend_set_sort_layer},
        {"UnityEngine.Renderer::get_sortingLayerID", rend_get_sort_layer},
        {"UnityEngine.Renderer::get_sortingLayerID_Injected", rend_get_sort_layer},
        {"UnityEngine.Renderer::set_enabled", rend_set_enabled},
        {"UnityEngine.Renderer::set_enabled_Injected", rend_set_enabled},
        {"UnityEngine.Renderer::get_enabled", rend_get_enabled},
        {"UnityEngine.Renderer::get_enabled_Injected", rend_get_enabled},
        {"UnityEngine.SpriteRenderer::set_sprite", sr_set_sprite},
        {"UnityEngine.SpriteRenderer::set_sprite_Injected", sr_set_sprite},
        {"UnityEngine.SpriteRenderer::get_sprite", sr_get_sprite_obj},
        {"UnityEngine.SpriteRenderer::get_sprite_Injected", sr_get_sprite},
        {"UnityEngine.SpriteRenderer::set_color", sr_set_color},
        {"UnityEngine.SpriteRenderer::set_color_Injected", sr_set_color},
        {"UnityEngine.SpriteRenderer::get_color", sr_get_color},
        {"UnityEngine.SpriteRenderer::get_color_Injected", sr_get_color},
        {"UnityEngine.SpriteRenderer::set_flipX", sr_set_flip_x},
        {"UnityEngine.SpriteRenderer::set_flipX_Injected", sr_set_flip_x},
        {"UnityEngine.SpriteRenderer::get_flipX", sr_get_flip_x},
        {"UnityEngine.SpriteRenderer::get_flipX_Injected", sr_get_flip_x},
        {"UnityEngine.SpriteRenderer::set_flipY", sr_set_flip_y},
        {"UnityEngine.SpriteRenderer::set_flipY_Injected", sr_set_flip_y},
        {"UnityEngine.SpriteRenderer::get_flipY", sr_get_flip_y},
        {"UnityEngine.SpriteRenderer::get_flipY_Injected", sr_get_flip_y},
        {"UnityEngine.SpriteRenderer::set_size", sr_set_size},
        {"UnityEngine.SpriteRenderer::set_size_Injected", sr_set_size},
        {"UnityEngine.SpriteRenderer::get_size", sr_get_size},
        {"UnityEngine.SpriteRenderer::get_size_Injected", sr_get_size},
        {"UnityEngine.SpriteRenderer::set_drawMode", sr_set_draw_mode},
        {"UnityEngine.SpriteRenderer::set_drawMode_Injected", sr_set_draw_mode},
        {"UnityEngine.SpriteRenderer::get_drawMode", sr_get_draw_mode},
        {"UnityEngine.SpriteRenderer::get_drawMode_Injected", sr_get_draw_mode},
        {"UnityEngine.SpriteRenderer::set_maskInteraction", sr_set_mask_interaction},
        {"UnityEngine.SpriteRenderer::set_maskInteraction_Injected", sr_set_mask_interaction},
        {"UnityEngine.SpriteRenderer::get_maskInteraction", sr_get_mask_interaction},
        {"UnityEngine.SpriteRenderer::get_maskInteraction_Injected", sr_get_mask_interaction},
        {"UnityEngine.SpriteMask::set_sprite", sr_set_sprite},
        {"UnityEngine.SpriteMask::set_sprite_Injected", sr_set_sprite},
        {"UnityEngine.SpriteMask::get_sprite", sr_get_sprite_obj},
        {"UnityEngine.SpriteMask::get_sprite_Injected", sr_get_sprite},
        {"UnityEngine.SpriteMask::get_alphaCutoff",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             float v = 0.2f;
             if (self && argc >= 1) {
                 if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                     v = n->sm_alpha_cutoff;
                 }
             }
             if (res) {
                 res->kind = PROSCENIA_VAL_F32;
                 res->as.f32 = v;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.SpriteMask::get_alphaCutoff_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             float v = 0.2f;
             if (self && argc >= 1) {
                 if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]))) {
                     v = n->sm_alpha_cutoff;
                 }
             }
             if (res) {
                 res->kind = PROSCENIA_VAL_F32;
                 res->as.f32 = v;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.SpriteMask::set_alphaCutoff",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_F32) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     n->sm_alpha_cutoff = argv[1].as.f32;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.SpriteMask::set_alphaCutoff_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_F32) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     n->sm_alpha_cutoff = argv[1].as.f32;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.SpriteMask::get_isCustomRangeActive", sm_get_custom_range},
        {"UnityEngine.SpriteMask::get_isCustomRangeActive_Injected", sm_get_custom_range},
        {"UnityEngine.SpriteMask::set_isCustomRangeActive", sm_set_custom_range},
        {"UnityEngine.SpriteMask::set_isCustomRangeActive_Injected", sm_set_custom_range},
        {"UnityEngine.SpriteMask::get_frontSortingOrder", sm_get_front_order},
        {"UnityEngine.SpriteMask::get_frontSortingOrder_Injected", sm_get_front_order},
        {"UnityEngine.SpriteMask::set_frontSortingOrder", sm_set_front_order},
        {"UnityEngine.SpriteMask::set_frontSortingOrder_Injected", sm_set_front_order},
        {"UnityEngine.SpriteMask::get_backSortingOrder", sm_get_back_order},
        {"UnityEngine.SpriteMask::get_backSortingOrder_Injected", sm_get_back_order},
        {"UnityEngine.SpriteMask::set_backSortingOrder", sm_set_back_order},
        {"UnityEngine.SpriteMask::set_backSortingOrder_Injected", sm_set_back_order},
        {"UnityEngine.SpriteMask::get_frontSortingLayerID", sm_get_front_layer},
        {"UnityEngine.SpriteMask::get_frontSortingLayerID_Injected", sm_get_front_layer},
        {"UnityEngine.SpriteMask::set_frontSortingLayerID", sm_set_front_layer},
        {"UnityEngine.SpriteMask::set_frontSortingLayerID_Injected", sm_set_front_layer},
        {"UnityEngine.SpriteMask::get_backSortingLayerID", sm_get_back_layer},
        {"UnityEngine.SpriteMask::get_backSortingLayerID_Injected", sm_get_back_layer},
        {"UnityEngine.SpriteMask::set_backSortingLayerID", sm_set_back_layer},
        {"UnityEngine.SpriteMask::set_backSortingLayerID_Injected", sm_set_back_layer},
        {"UnityEngine.Renderer::set_forceRenderingOff_Injected", tr_noop},
        {"UnityEngine.Renderer::get_forceRenderingOff_Injected", app_get_is_editor},
        {"UnityEngine.Renderer::Internal_SetPropertyBlock", rend_set_mpb},
        {"UnityEngine.Renderer::Internal_SetPropertyBlock_Injected", rend_set_mpb},
        {"UnityEngine.Renderer::Internal_GetPropertyBlock", rend_get_mpb},
        {"UnityEngine.Renderer::Internal_GetPropertyBlock_Injected", rend_get_mpb},
        {"UnityEngine.Renderer::Internal_SetPropertyBlockMaterialIndex", rend_set_mpb},
        {"UnityEngine.Renderer::Internal_SetPropertyBlockMaterialIndex_Injected", rend_set_mpb},
        {"UnityEngine.Renderer::set_shadowCastingMode_Injected", tr_noop},
        {"UnityEngine.Renderer::set_receiveShadows_Injected", tr_noop},
        {"UnityEngine.Renderer::set_lightProbeUsage_Injected", tr_noop},
        {"UnityEngine.Renderer::set_reflectionProbeUsage_Injected", tr_noop},
        {"UnityEngine.Renderer::set_motionVectorGenerationMode_Injected", tr_noop},
        {"UnityEngine.Renderer::get_bounds", renderer_get_bounds_fn},
        {"UnityEngine.Renderer::get_bounds_Injected", renderer_get_bounds_fn},
    };
    for (const auto& b : bindings) {
        out.add(b.sig, b.fn);
    }
}

} // namespace proscenia
