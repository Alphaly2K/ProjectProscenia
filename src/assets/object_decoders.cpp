#include "proscenia/assets/object_decoders.hpp"

#include "proscenia/assets/binary_reader.hpp"

namespace proscenia {

namespace {

constexpr uint32_t kMaxArrayCount = 1000000u;

Result<PPtr> read_pptr(BinaryReader& r) {
    auto fid = r.read_i32();
    auto pid = r.read_i64();
    if (!fid || !pid) {
        return Result<PPtr>::fail(ErrorCode::FormatError, "Truncated PPtr");
    }
    return Result<PPtr>::ok(PPtr{fid.value(), pid.value()});
}

Result<bool> read_bool(BinaryReader& r) {
    auto v = r.read_u8();
    if (!v) {
        return Result<bool>::fail(v.error().code, v.error().message);
    }
    return Result<bool>::ok(v.value() != 0);
}

Result<uint16_t> read_u16(BinaryReader& r) {
    auto b = r.read_bytes(2);
    if (!b) {
        return Result<uint16_t>::fail(b.error().code, b.error().message);
    }
    const auto s = b.value();
    if (r.byte_order() == ByteOrder::Little) {
        return Result<uint16_t>::ok(static_cast<uint16_t>(s[0] | (s[1] << 8u)));
    }
    return Result<uint16_t>::ok(static_cast<uint16_t>((s[0] << 8u) | s[1]));
}

Result<Vec2> read_vec2(BinaryReader& r) {
    auto x = r.read_f32();
    auto y = r.read_f32();
    if (!x || !y) {
        return Result<Vec2>::fail(ErrorCode::FormatError, "Truncated Vec2");
    }
    return Result<Vec2>::ok(Vec2{x.value(), y.value()});
}

Result<Vec3> read_vec3(BinaryReader& r) {
    auto x = r.read_f32();
    auto y = r.read_f32();
    auto z = r.read_f32();
    if (!x || !y || !z) {
        return Result<Vec3>::fail(ErrorCode::FormatError, "Truncated Vec3");
    }
    return Result<Vec3>::ok(Vec3{x.value(), y.value(), z.value()});
}

Result<Vec4> read_vec4(BinaryReader& r) {
    auto x = r.read_f32();
    auto y = r.read_f32();
    auto z = r.read_f32();
    auto w = r.read_f32();
    if (!x || !y || !z || !w) {
        return Result<Vec4>::fail(ErrorCode::FormatError, "Truncated Vec4");
    }
    return Result<Vec4>::ok(Vec4{x.value(), y.value(), z.value(), w.value()});
}

Result<Rect> read_rect(BinaryReader& r) {
    auto v = read_vec4(r);
    if (!v) {
        return Result<Rect>::fail(v.error().code, v.error().message);
    }
    return Result<Rect>::ok(Rect{v.value().x, v.value().y, v.value().z, v.value().w});
}

Result<Quat> read_quat(BinaryReader& r) {
    auto x = r.read_f32();
    auto y = r.read_f32();
    auto z = r.read_f32();
    auto w = r.read_f32();
    if (!x || !y || !z || !w) {
        return Result<Quat>::fail(ErrorCode::FormatError, "Truncated Quat");
    }
    return Result<Quat>::ok(Quat{x.value(), y.value(), z.value(), w.value()});
}

Result<TransformAsset> read_transform_fields(BinaryReader& r) {
    auto go_r = read_pptr(r);
    auto rot_r = read_quat(r);
    auto pos_r = read_vec3(r);
    auto scale_r = read_vec3(r);
    auto child_count_r = r.read_u32();
    if (!go_r || !rot_r || !pos_r || !scale_r || !child_count_r ||
        child_count_r.value() > kMaxArrayCount) {
        return Result<TransformAsset>::fail(ErrorCode::FormatError, "Invalid Transform fields");
    }
    TransformAsset out{};
    out.game_object = go_r.value();
    out.local_rotation = rot_r.value();
    out.local_position = pos_r.value();
    out.local_scale = scale_r.value();
    out.children.reserve(child_count_r.value());
    for (uint32_t i = 0; i < child_count_r.value(); ++i) {
        auto c = read_pptr(r);
        if (!c) {
            return Result<TransformAsset>::fail(c.error().code, c.error().message);
        }
        out.children.push_back(c.value());
    }
    auto father_r = read_pptr(r);
    if (!father_r) {
        return Result<TransformAsset>::fail(father_r.error().code, father_r.error().message);
    }
    out.father = father_r.value();
    return Result<TransformAsset>::ok(std::move(out));
}

bool version_at_least(const UnityVersion& v, uint32_t major, uint32_t minor = 0,
                      uint32_t patch = 0) noexcept {
    if (v.major != major) return v.major > major;
    if (v.minor != minor) return v.minor > minor;
    return v.patch >= patch;
}

// Skips the version-dependent Renderer base class uint8 flags (after m_GameObject + m_Enabled),
// aligns to 4 bytes, and skips m_RenderingLayerMask (2018.1+) and m_RendererPriority (2018.3+).
// Version tiers (derived from public Unity Renderer serialization layout and verified black-box
// on 2018.2.19f1 and 6000.0.48f1 fixtures):
//   < 2018.1       : 7 u8 flags, 0B mask/priority
//   2018.1..2018.2 : 6 u8 flags, 4B (m_RenderingLayerMask)
//   2018.3..2019.2 : 6 u8 flags, 8B (m_RenderingLayerMask + m_RendererPriority)
//   2019.3..2019.4 : 7 u8 flags, 8B
//   2020.1..2021.1 : 8 u8 flags, 8B
//   2021.2..2022.x : 9 u8 flags, 8B
//   2023.x         : 11 u8 flags, 8B
//   >= 6000.0      : 12 u8 flags, 8B
bool skip_renderer_flags_and_mask(BinaryReader& r, const UnityVersion& version) {
    size_t u8_flags = 9u;
    size_t mask_and_priority_bytes = 0u;
    if (version.major >= 6000u) {
        u8_flags = 12u;
        mask_and_priority_bytes = 8u;
    } else if (version.major >= 2023u) {
        u8_flags = 11u;
        mask_and_priority_bytes = 8u;
    } else if (version_at_least(version, 2021u, 2u)) {
        u8_flags = 9u;
        mask_and_priority_bytes = 8u;
    } else if (version_at_least(version, 2020u, 1u)) {
        u8_flags = 8u;
        mask_and_priority_bytes = 8u;
    } else if (version_at_least(version, 2019u, 3u)) {
        u8_flags = 7u;
        mask_and_priority_bytes = 8u;
    } else if (version_at_least(version, 2018u, 3u)) {
        u8_flags = 6u;
        mask_and_priority_bytes = 8u;
    } else if (version_at_least(version, 2018u, 1u)) {
        u8_flags = 6u;
        mask_and_priority_bytes = 4u;
    } else {
        u8_flags = 7u;
        mask_and_priority_bytes = 0u;
    }
    return static_cast<bool>(r.skip(u8_flags)) && static_cast<bool>(r.align(4u)) &&
           static_cast<bool>(r.skip(mask_and_priority_bytes));
}

} // namespace

Result<GameObjectAsset> decode_game_object(std::span<const uint8_t> payload, bool big_endian) {
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    auto count_r = r.read_u32();
    if (!count_r || count_r.value() > kMaxArrayCount) {
        return Result<GameObjectAsset>::fail(ErrorCode::FormatError,
                                             "Invalid GameObject component count");
    }
    GameObjectAsset out{};
    out.components.reserve(count_r.value());
    for (uint32_t i = 0; i < count_r.value(); ++i) {
        auto p = read_pptr(r);
        if (!p) {
            return Result<GameObjectAsset>::fail(p.error().code, p.error().message);
        }
        out.components.push_back(p.value());
    }
    auto layer_r = r.read_u32();
    auto name_r = r.read_aligned_string();
    auto tag_r = read_u16(r);
    auto active_r = read_bool(r);
    if (!layer_r || !name_r || !tag_r || !active_r) {
        return Result<GameObjectAsset>::fail(ErrorCode::FormatError, "Truncated GameObject fields");
    }
    out.layer = layer_r.value();
    out.name = name_r.value();
    out.tag = tag_r.value();
    out.is_active = active_r.value();
    return Result<GameObjectAsset>::ok(std::move(out));
}

Result<TransformAsset> decode_transform(std::span<const uint8_t> payload, bool big_endian) {
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    return read_transform_fields(r);
}

Result<RectTransformAsset> decode_rect_transform(std::span<const uint8_t> payload,
                                                 bool big_endian) {
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    auto tr_r = read_transform_fields(r);
    if (!tr_r) {
        return Result<RectTransformAsset>::fail(tr_r.error().code, tr_r.error().message);
    }
    auto amin = read_vec2(r);
    auto amax = read_vec2(r);
    auto apos = read_vec2(r);
    auto sd = read_vec2(r);
    auto piv = read_vec2(r);
    if (!amin || !amax || !apos || !sd || !piv) {
        return Result<RectTransformAsset>::fail(ErrorCode::FormatError,
                                                "Truncated RectTransform fields");
    }
    return Result<RectTransformAsset>::ok(RectTransformAsset{
        tr_r.value(), amin.value(), amax.value(), apos.value(), sd.value(), piv.value()});
}

Result<CanvasAsset> decode_canvas(std::span<const uint8_t> payload,
                                  const UnityVersion& version, bool big_endian) {
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    auto go_r = read_pptr(r);
    auto en_r = read_bool(r);
    if (auto a = r.align(4); !a) {
        return Result<CanvasAsset>::fail(a.error().code, a.error().message);
    }
    auto mode_r = r.read_i32();
    auto cam_r = read_pptr(r);
    auto dist_r = r.read_f32();
    auto pp_r = read_bool(r);
    auto recv_r = read_bool(r);
    auto ovs_r = read_bool(r);
    auto ovp_r = read_bool(r);
    auto bucket_r = r.read_f32();
    // m_VertexColorAlwaysGammaSpace (bool, align 4) and m_UpdateRectTransformForStandalone (i32)
    // were added in Unity 2022.2. Verified absent black-box on 2018.2.19f1 level0 (55B) and
    // present on 6000.3.2f1 level0 (63B).
    if (version_at_least(version, 2022, 2)) {
        auto gamma_r = read_bool(r);
        if (!gamma_r) {
            return Result<CanvasAsset>::fail(gamma_r.error().code, gamma_r.error().message);
        }
        if (auto a = r.align(4); !a) {
            return Result<CanvasAsset>::fail(a.error().code, a.error().message);
        }
    }
    auto shader_ch_r = r.read_i32();
    if (version_at_least(version, 2022, 2)) {
        auto upd_rt_r = r.read_i32();
        if (!upd_rt_r) {
            return Result<CanvasAsset>::fail(upd_rt_r.error().code, upd_rt_r.error().message);
        }
    }
    auto layer_r = r.read_i32();
    auto order_bytes = r.read_bytes(2);
    auto disp_r = r.read_u8();
    if (!go_r || !en_r || !mode_r || !cam_r || !dist_r || !pp_r || !recv_r || !ovs_r || !ovp_r ||
        !bucket_r || !shader_ch_r || !layer_r || !order_bytes || !disp_r) {
        return Result<CanvasAsset>::fail(ErrorCode::FormatError, "Truncated Canvas fields");
    }
    const auto ob = order_bytes.value();
    const uint16_t raw_ord = r.byte_order() == ByteOrder::Little
                                 ? static_cast<uint16_t>(ob[0] | (ob[1] << 8u))
                                 : static_cast<uint16_t>((ob[0] << 8u) | ob[1]);
    return Result<CanvasAsset>::ok(CanvasAsset{
        go_r.value(),
        en_r.value(),
        mode_r.value(),
        cam_r.value(),
        dist_r.value(),
        pp_r.value(),
        ovs_r.value(),
        layer_r.value(),
        static_cast<int16_t>(raw_ord),
        static_cast<int8_t>(disp_r.value()),
    });
}

Result<CanvasAsset> decode_canvas(std::span<const uint8_t> payload, bool big_endian) {
    return decode_canvas(payload, UnityVersion{6000, 0, 0, 'f', 0, "6000.0.0f0"}, big_endian);
}

Result<CanvasGroupAsset> decode_canvas_group(std::span<const uint8_t> payload, bool big_endian) {
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    auto go_r = read_pptr(r);
    auto en_r = read_bool(r);
    if (auto a = r.align(4); !a) {
        return Result<CanvasGroupAsset>::fail(a.error().code, a.error().message);
    }
    auto alpha_r = r.read_f32();
    auto inter_r = read_bool(r);
    auto block_r = read_bool(r);
    auto ignore_r = read_bool(r);
    if (!go_r || !en_r || !alpha_r || !inter_r || !block_r || !ignore_r) {
        return Result<CanvasGroupAsset>::fail(ErrorCode::FormatError,
                                              "Truncated CanvasGroup fields");
    }
    return Result<CanvasGroupAsset>::ok(CanvasGroupAsset{
        go_r.value(), en_r.value(), alpha_r.value(), inter_r.value(), block_r.value(),
        ignore_r.value()});
}

Result<CameraAsset> decode_camera(std::span<const uint8_t> payload,
                                  const UnityVersion& version, bool big_endian) {
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    auto go_r = read_pptr(r);
    auto en_r = read_bool(r);
    if (auto a = r.align(4); !a) {
        return Result<CameraAsset>::fail(a.error().code, a.error().message);
    }
    auto clear_r = r.read_u32();
    auto bg_r = read_vec4(r);
    // Physical camera block before m_NormalizedViewPortRect (offset 0x24):
    // - < 2018.2: 0 bytes
    // - 2018.2: 24 bytes (projectionMatrixMode, sensorSize(2), lensShift(2), focalLength);
    //   verified black-box on 2018.2.19f1 level0 (all 4 Camera objects = 144B).
    // - 2018.3..2022.1: 28 bytes (+ gateFitMode).
    // - 2022.2..6000.x: 64 bytes (16 * 4); verified black-box on 6000.3.x level0 (184B).
    size_t physical_block_bytes = 0u;
    if (version_at_least(version, 2022, 2)) {
        physical_block_bytes = 64u;
    } else if (version_at_least(version, 2018, 3)) {
        physical_block_bytes = 28u;
    } else if (version_at_least(version, 2018, 2)) {
        physical_block_bytes = 24u;
    }
    if (physical_block_bytes > 0u) {
        if (auto s = r.skip(physical_block_bytes); !s) {
            return Result<CameraAsset>::fail(s.error().code, s.error().message);
        }
    }
    auto vp_r = read_rect(r);
    auto near_r = r.read_f32();
    auto far_r = r.read_f32();
    auto fov_r = r.read_f32();
    auto ortho_r = read_bool(r);
    if (auto a = r.align(4); !a) {
        return Result<CameraAsset>::fail(a.error().code, a.error().message);
    }
    auto ortho_sz_r = r.read_f32();
    auto depth_r = r.read_f32();
    auto mask_r = r.read_u32();
    if (!go_r || !en_r || !clear_r || !bg_r || !vp_r || !near_r || !far_r || !fov_r || !ortho_r ||
        !ortho_sz_r || !depth_r || !mask_r) {
        return Result<CameraAsset>::fail(ErrorCode::FormatError, "Truncated Camera fields");
    }
    PPtr target_tex{};
    // Optional trailing m_RenderingPath (int32) + m_TargetTexture (PPtr<RenderTexture>).
    // Layout verified black-box on Unity 2018.2.19f1 (144B, offset 104) and 6000.3.2f1 (184B, 144).
    if (r.remaining() >= 16u) {
        auto rpath_r = r.read_i32();
        auto tt_r = read_pptr(r);
        if (rpath_r && tt_r) {
            target_tex = tt_r.value();
        }
    }
    return Result<CameraAsset>::ok(CameraAsset{
        go_r.value(),
        en_r.value(),
        clear_r.value(),
        Color{bg_r.value().x, bg_r.value().y, bg_r.value().z, bg_r.value().w},
        vp_r.value(),
        near_r.value(),
        far_r.value(),
        fov_r.value(),
        ortho_r.value(),
        ortho_sz_r.value(),
        depth_r.value(),
        mask_r.value(),
        target_tex,
    });
}

Result<CameraAsset> decode_camera(std::span<const uint8_t> payload, bool big_endian) {
    return decode_camera(payload, UnityVersion{6000, 0, 0, 'f', 0, "6000.0.0f0"}, big_endian);
}

Result<MonoBehaviourHeader> decode_mono_behaviour_header(std::span<const uint8_t> payload,
                                                         bool big_endian) {
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    auto go_r = read_pptr(r);
    auto en_r = read_bool(r);
    if (auto a = r.align(4); !a) {
        return Result<MonoBehaviourHeader>::fail(a.error().code, a.error().message);
    }
    auto script_r = read_pptr(r);
    auto name_r = r.read_aligned_string();
    if (!go_r || !en_r || !script_r || !name_r) {
        return Result<MonoBehaviourHeader>::fail(ErrorCode::FormatError,
                                                 "Truncated MonoBehaviour header");
    }
    return Result<MonoBehaviourHeader>::ok(
        MonoBehaviourHeader{go_r.value(), en_r.value(), script_r.value(), name_r.value(),
                            r.position()});
}

Result<SpriteAsset> decode_sprite(std::span<const uint8_t> payload, bool big_endian) {
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    auto name_r = r.read_aligned_string();
    auto rect_r = read_rect(r);
    auto offset_r = read_vec2(r);
    auto border_r = read_vec4(r);
    auto ppu_r = r.read_f32();
    auto pivot_r = read_vec2(r);
    auto extrude_r = r.read_u32();
    auto is_poly_r = read_bool(r);
    if (auto a = r.align(4); !a) {
        return Result<SpriteAsset>::fail(a.error().code, a.error().message);
    }
    // RenderDataKey: GUID (16 bytes) + int64 (8 bytes).
    std::array<uint8_t, 24> render_data_key{};
    auto rdk_r = r.read_bytes(24u);
    if (!rdk_r) {
        return Result<SpriteAsset>::fail(rdk_r.error().code, rdk_r.error().message);
    }
    std::memcpy(render_data_key.data(), rdk_r.value().data(), 24u);
    auto tag_count_r = r.read_u32();
    if (!tag_count_r || tag_count_r.value() > 10000u) {
        return Result<SpriteAsset>::fail(ErrorCode::FormatError, "Invalid Sprite atlas tag count");
    }
    for (uint32_t i = 0; i < tag_count_r.value(); ++i) {
        if (auto t = r.read_aligned_string(); !t) {
            return Result<SpriteAsset>::fail(t.error().code, t.error().message);
        }
    }
    auto atlas_r = read_pptr(r);
    auto tex_r = read_pptr(r);       // m_RD.texture
    auto alpha_tex_r = read_pptr(r); // m_RD.alphaTexture
    if (!name_r || !rect_r || !offset_r || !border_r || !ppu_r || !pivot_r || !extrude_r ||
        !is_poly_r || !atlas_r || !tex_r || !alpha_tex_r) {
        return Result<SpriteAsset>::fail(ErrorCode::FormatError, "Truncated Sprite fields");
    }
    return Result<SpriteAsset>::ok(SpriteAsset{
        name_r.value(),
        rect_r.value(),
        offset_r.value(),
        border_r.value(),
        ppu_r.value(),
        pivot_r.value(),
        render_data_key,
        atlas_r.value(),
        tex_r.value(),
        alpha_tex_r.value(),
    });
}

Result<SpriteAtlasAsset> decode_sprite_atlas(std::span<const uint8_t> payload,
                                             const UnityVersion& version, bool big_endian) {
    // Public Unity SpriteAtlas (class_id 687078895) layout verified black-box on Unity 6000.0.48f1:
    //   m_Name(string), m_PackedSprites(vec<PPtr>), m_PackedSpriteNamesToIndex(vec<string>),
    //   m_RenderDataMap(map<pair<GUID(16B), i64(8B)>, SpriteAtlasData>),
    //   m_Tag(string), m_IsVariant(bool, aligned 4).
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    auto name_r = r.read_aligned_string();
    auto ps_cnt_r = r.read_u32();
    if (!name_r || !ps_cnt_r || ps_cnt_r.value() > 100000u) {
        return Result<SpriteAtlasAsset>::fail(ErrorCode::FormatError,
                                              "Invalid SpriteAtlas header");
    }
    SpriteAtlasAsset out{};
    out.name = std::move(name_r.value());
    out.packed_sprites.reserve(ps_cnt_r.value());
    for (uint32_t i = 0; i < ps_cnt_r.value(); ++i) {
        auto pp = read_pptr(r);
        if (!pp) {
            return Result<SpriteAtlasAsset>::fail(ErrorCode::FormatError,
                                                  "Truncated SpriteAtlas packed sprites");
        }
        out.packed_sprites.push_back(pp.value());
    }
    auto nm_cnt_r = r.read_u32();
    if (!nm_cnt_r || nm_cnt_r.value() > 100000u) {
        return Result<SpriteAtlasAsset>::fail(ErrorCode::FormatError,
                                              "Invalid SpriteAtlas name list");
    }
    out.packed_sprite_names.reserve(nm_cnt_r.value());
    for (uint32_t i = 0; i < nm_cnt_r.value(); ++i) {
        auto s = r.read_aligned_string();
        if (!s) {
            return Result<SpriteAtlasAsset>::fail(ErrorCode::FormatError,
                                                  "Truncated SpriteAtlas name entry");
        }
        out.packed_sprite_names.push_back(std::move(s.value()));
    }
    auto map_cnt_r = r.read_u32();
    if (!map_cnt_r || map_cnt_r.value() > 100000u) {
        return Result<SpriteAtlasAsset>::fail(ErrorCode::FormatError,
                                              "Invalid SpriteAtlas render data map");
    }
    const bool has_atlas_rect_offset = version_at_least(version, 2018, 2);
    const bool has_secondary_textures = version_at_least(version, 2020, 2);
    out.render_data_map.reserve(map_cnt_r.value());
    for (uint32_t i = 0; i < map_cnt_r.value(); ++i) {
        auto key_r = r.read_bytes(24u);
        auto tex_r = read_pptr(r);
        auto alpha_r = read_pptr(r);
        auto rect_r = read_rect(r);
        auto off_r = read_vec2(r);
        Vec2 atlas_off{};
        if (has_atlas_rect_offset) {
            auto ao_r = read_vec2(r);
            if (!ao_r) {
                return Result<SpriteAtlasAsset>::fail(ErrorCode::FormatError,
                                                      "Truncated SpriteAtlas atlasRectOffset");
            }
            atlas_off = ao_r.value();
        }
        auto uvt_r = read_vec4(r);
        auto ds_r = r.read_f32();
        auto sr_r = r.read_u32();
        if (!key_r || !tex_r || !alpha_r || !rect_r || !off_r || !uvt_r || !ds_r || !sr_r) {
            return Result<SpriteAtlasAsset>::fail(ErrorCode::FormatError,
                                                  "Truncated SpriteAtlasData entry");
        }
        if (has_secondary_textures) {
            auto sec_cnt_r = r.read_u32();
            if (!sec_cnt_r || sec_cnt_r.value() > 1024u) {
                return Result<SpriteAtlasAsset>::fail(ErrorCode::FormatError,
                                                      "Invalid SpriteAtlas secondaryTextures");
            }
            for (uint32_t si = 0; si < sec_cnt_r.value(); ++si) {
                auto stex = read_pptr(r);
                auto sname = r.read_aligned_string();
                if (!stex || !sname) {
                    return Result<SpriteAtlasAsset>::fail(
                        ErrorCode::FormatError, "Truncated SpriteAtlas secondaryTexture");
                }
            }
        }
        std::array<uint8_t, 24> key{};
        std::memcpy(key.data(), key_r.value().data(), 24u);
        out.render_data_map.emplace_back(
            key, SpriteAtlasData{tex_r.value(), alpha_r.value(), rect_r.value(), off_r.value(),
                                 atlas_off, uvt_r.value(), ds_r.value(), sr_r.value()});
    }
    if (auto tag_r = r.read_aligned_string(); tag_r) {
        out.tag = std::move(tag_r.value());
    }
    if (auto iv_r = read_bool(r); iv_r) {
        out.is_variant = iv_r.value();
    }
    return Result<SpriteAtlasAsset>::ok(std::move(out));
}

Result<SpriteRendererAsset> decode_sprite_renderer(std::span<const uint8_t> payload,
                                                   const UnityVersion& version, bool big_endian) {
    // Public Unity SpriteRenderer (class_id 212) binary layout derived from public docs
    // and version-gated Renderer header flags:
    //   m_GameObject(PPtr), m_Enabled(u8), Renderer flags(u8*N, aligned 4),
    //   m_LightmapIndex(u16), m_LightmapIndexDynamic(u16), m_LightmapTilingOffset(Vec4*2),
    //   m_Materials(vector<PPtr>), m_StaticBatchInfo(u16*2), m_StaticBatchRoot(PPtr),
    //   m_ProbeAnchor(PPtr), m_LightProbeVolumeOverride(PPtr),
    //   m_SortingLayerID(i32), m_SortingLayer(i16), m_SortingOrder(i16),
    //   m_Sprite(PPtr), m_Color(Color), m_FlipX(u8), m_FlipY(u8)...
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    auto go_r = read_pptr(r);
    auto en_r = read_bool(r);
    if (!go_r || !en_r) {
        return Result<SpriteRendererAsset>::fail(ErrorCode::FormatError,
                                                 "Truncated SpriteRenderer header");
    }
    if (!skip_renderer_flags_and_mask(r, version)) {
        return Result<SpriteRendererAsset>::fail(ErrorCode::FormatError,
                                                 "Truncated SpriteRenderer flags/mask");
    }
    // m_LightmapIndex(2) + m_LightmapIndexDynamic(2) + 2*Vec4(32).
    if (!r.skip(36u)) {
        return Result<SpriteRendererAsset>::fail(ErrorCode::FormatError,
                                                 "Truncated SpriteRenderer lightmap data");
    }
    auto mat_count_r = r.read_u32();
    if (!mat_count_r || mat_count_r.value() > 1024u) {
        return Result<SpriteRendererAsset>::fail(ErrorCode::FormatError,
                                                 "Invalid SpriteRenderer material count");
    }
    std::vector<PPtr> materials;
    materials.reserve(mat_count_r.value());
    for (uint32_t i = 0; i < mat_count_r.value(); ++i) {
        auto mp = read_pptr(r);
        if (!mp) {
            return Result<SpriteRendererAsset>::fail(ErrorCode::FormatError,
                                                     "Truncated SpriteRenderer materials");
        }
        materials.push_back(mp.value());
    }
    // m_StaticBatchInfo(4) + m_StaticBatchRoot(12) + m_ProbeAnchor(12) +
    // m_LightProbeVolumeOverride(12), followed by m_SortingLayerID(4) + m_SortingLayer(2) +
    // m_SortingOrder(2) in runtime player builds.
    if (!r.skip(4u + 12u + 12u + 12u)) {
        return Result<SpriteRendererAsset>::fail(ErrorCode::FormatError,
                                                 "Truncated SpriteRenderer probe/batch data");
    }
    auto sort_layer_id_r = r.read_i32();
    auto sort_layer_r = r.read_bytes(2u);
    auto sort_order_bytes = r.read_bytes(2u);
    auto sprite_r = read_pptr(r);
    auto cr = r.read_f32();
    auto cg = r.read_f32();
    auto cb = r.read_f32();
    auto ca = r.read_f32();
    auto fx_r = read_bool(r);
    auto fy_r = read_bool(r);
    if (!sort_layer_id_r || !sort_layer_r || !sort_order_bytes || !sprite_r || !cr || !cg || !cb ||
        !ca || !fx_r || !fy_r) {
        return Result<SpriteRendererAsset>::fail(ErrorCode::FormatError,
                                                 "Truncated SpriteRenderer sprite fields");
    }
    const auto sob = sort_order_bytes.value();
    const uint16_t raw_order = big_endian ? static_cast<uint16_t>((sob[0] << 8u) | sob[1])
                                          : static_cast<uint16_t>(sob[0] | (sob[1] << 8u));
    int32_t draw_mode = 0;
    Vec2 size{0.0f, 0.0f};
    int32_t mask_interaction = 0;
    if (r.align(4u) && r.remaining() >= 12u) {
        auto dm_r = r.read_i32();
        auto sz_r = read_vec2(r);
        if (dm_r && sz_r && dm_r.value() >= 0 && dm_r.value() <= 2 &&
            std::isfinite(sz_r.value().x) && std::isfinite(sz_r.value().y)) {
            draw_mode = dm_r.value();
            size = sz_r.value();
            // Trailing public SpriteRenderer fields:
            //   m_AdaptiveModeThreshold(f32), m_SpriteTileMode(i32),
            //   m_WasSpriteAssigned(u8, align4), m_MaskInteraction(i32), m_SpriteSortPoint(i32).
            if (r.remaining() >= 16u && r.skip(8u)) {
                auto was_assigned_r = r.read_u8();
                if (was_assigned_r && r.align(4u) && r.remaining() >= 4u) {
                    auto mi_r = r.read_i32();
                    if (mi_r && mi_r.value() >= 0 && mi_r.value() <= 2) {
                        mask_interaction = mi_r.value();
                    }
                }
            }
        }
    }
    return Result<SpriteRendererAsset>::ok(SpriteRendererAsset{
        go_r.value(),
        en_r.value(),
        sort_layer_id_r.value(),
        static_cast<int16_t>(raw_order),
        sprite_r.value(),
        Color{cr.value(), cg.value(), cb.value(), ca.value()},
        fx_r.value(),
        fy_r.value(),
        draw_mode,
        size,
        std::move(materials),
        mask_interaction,
    });
}

Result<MeshRendererAsset> decode_mesh_renderer(std::span<const uint8_t> payload,
                                               const UnityVersion& version, bool big_endian) {
    // Public Unity MeshRenderer (class_id 23) shares the base Renderer header with SpriteRenderer.
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    auto go_r = read_pptr(r);
    auto en_r = read_bool(r);
    if (!go_r || !en_r) {
        return Result<MeshRendererAsset>::fail(ErrorCode::FormatError,
                                               "Truncated MeshRenderer header");
    }
    if (!skip_renderer_flags_and_mask(r, version)) {
        return Result<MeshRendererAsset>::fail(ErrorCode::FormatError,
                                               "Truncated MeshRenderer flags/mask");
    }
    if (!r.skip(36u)) {
        return Result<MeshRendererAsset>::fail(ErrorCode::FormatError,
                                               "Truncated MeshRenderer lightmap data");
    }
    auto mat_count_r = r.read_u32();
    if (!mat_count_r || mat_count_r.value() > 1024u) {
        return Result<MeshRendererAsset>::fail(ErrorCode::FormatError,
                                               "Invalid MeshRenderer material count");
    }
    std::vector<PPtr> materials;
    materials.reserve(mat_count_r.value());
    for (uint32_t i = 0; i < mat_count_r.value(); ++i) {
        auto mp = read_pptr(r);
        if (!mp) {
            return Result<MeshRendererAsset>::fail(ErrorCode::FormatError,
                                                   "Truncated MeshRenderer materials");
        }
        materials.push_back(mp.value());
    }
    int32_t sort_layer_id = 0;
    int16_t sort_order = 0;
    if (r.remaining() >= 48u && r.skip(40u)) {
        auto slid = r.read_i32();
        auto sl = r.read_bytes(2u);
        auto so = r.read_bytes(2u);
        if (slid && sl && so) {
            sort_layer_id = slid.value();
            const auto sob = so.value();
            const uint16_t raw_ord = big_endian ? static_cast<uint16_t>((sob[0] << 8u) | sob[1])
                                                : static_cast<uint16_t>(sob[0] | (sob[1] << 8u));
            sort_order = static_cast<int16_t>(raw_ord);
        }
    }
    return Result<MeshRendererAsset>::ok(
        MeshRendererAsset{go_r.value(), en_r.value(), std::move(materials), sort_layer_id,
                          sort_order});
}

namespace {

bool skip_packed_bit_vector_int(BinaryReader& r) noexcept {
    auto n_items = r.read_u32();
    auto data_sz = r.read_u32();
    if (!n_items || !data_sz) return false;
    if (!r.skip(data_sz.value()) || !r.align(4u)) return false;
    auto bit_sz = r.read_u8();
    if (!bit_sz || !r.align(4u)) return false;
    return true;
}

bool skip_packed_bit_vector_float(BinaryReader& r) noexcept {
    auto n_items = r.read_u32();
    if (!n_items || !r.skip(8u)) return false; // m_Range + m_Start
    auto data_sz = r.read_u32();
    if (!data_sz || !r.skip(data_sz.value()) || !r.align(4u)) return false;
    auto bit_sz = r.read_u8();
    if (!bit_sz || !r.align(4u)) return false;
    return true;
}

float half_to_float(uint16_t h) noexcept {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16u;
    const uint32_t exp = (h >> 10u) & 0x1Fu;
    const uint32_t mant = h & 0x03FFu;
    uint32_t fbits = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            fbits = sign;
        } else {
            uint32_t m = mant;
            int32_t e = -14;
            while ((m & 0x0400u) == 0u) {
                m <<= 1u;
                --e;
            }
            m &= 0x03FFu;
            fbits = sign | (static_cast<uint32_t>(e + 127) << 23u) | (m << 13u);
        }
    } else if (exp == 31u) {
        fbits = sign | 0x7F800000u | (mant << 13u);
    } else {
        fbits = sign | ((exp + 112u) << 23u) | (mant << 13u);
    }
    float out = 0.0f;
    std::memcpy(&out, &fbits, sizeof(out));
    return out;
}

uint32_t vertex_format_comp_bytes(uint8_t fmt, bool v2019_plus) noexcept {
    if (v2019_plus) {
        switch (fmt) {
            case 0: case 10: case 11: return 4u;
            case 1: case 4: case 5: case 8: case 9: return 2u;
            case 2: case 3: case 6: case 7: return 1u;
            default: return 4u;
        }
    }
    switch (fmt) {
        case 0: case 4: return 4u;
        case 1: return 2u;
        case 2: case 3: return 1u;
        default: return 4u;
    }
}

float read_vertex_comp_float(const uint8_t* ptr, uint8_t fmt, bool v2019_plus) noexcept {
    if (v2019_plus) {
        switch (fmt) {
            case 0: { float v = 0.0f; std::memcpy(&v, ptr, 4u); return v; }
            case 1: { uint16_t h = 0u; std::memcpy(&h, ptr, 2u); return half_to_float(h); }
            case 2: return static_cast<float>(ptr[0]) / 255.0f;
            case 3: return std::max(-1.0f, static_cast<float>(static_cast<int8_t>(ptr[0])) / 127.0f);
            case 4: { uint16_t u = 0u; std::memcpy(&u, ptr, 2u); return static_cast<float>(u) / 65535.0f; }
            case 5: { int16_t s = 0; std::memcpy(&s, ptr, 2u); return std::max(-1.0f, static_cast<float>(s) / 32767.0f); }
            default: return 0.0f;
        }
    }
    switch (fmt) {
        case 0: { float v = 0.0f; std::memcpy(&v, ptr, 4u); return v; }
        case 1: { uint16_t h = 0u; std::memcpy(&h, ptr, 2u); return half_to_float(h); }
        case 2:
        case 3: return static_cast<float>(ptr[0]) / 255.0f;
        default: return 0.0f;
    }
}

} // namespace

Result<MeshAsset> decode_mesh(std::span<const uint8_t> payload, const UnityVersion& version,
                              bool big_endian) {
    // Public Unity Mesh (class_id 43) binary layout (Unity 2018.2 through 6000.x).
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    MeshAsset out{};
    auto name_r = r.read_aligned_string();
    if (!name_r) return Result<MeshAsset>::fail(ErrorCode::FormatError, "Truncated Mesh name");
    out.name = name_r.value();

    auto sm_cnt = r.read_u32();
    if (!sm_cnt || sm_cnt.value() > 1024u) {
        return Result<MeshAsset>::fail(ErrorCode::FormatError, "Invalid Mesh submesh count");
    }
    out.sub_meshes.reserve(sm_cnt.value());
    for (uint32_t i = 0; i < sm_cnt.value(); ++i) {
        auto fb = r.read_u32();
        auto ic = r.read_u32();
        auto top = r.read_i32();
        auto bv = r.read_u32();
        auto fv = r.read_u32();
        auto vc = r.read_u32();
        if (!fb || !ic || !top || !bv || !fv || !vc || !r.skip(24u)) {
            return Result<MeshAsset>::fail(ErrorCode::FormatError, "Truncated Mesh submesh");
        }
        out.sub_meshes.push_back(
            MeshSubMeshDesc{fb.value(), ic.value(), top.value(), bv.value(), fv.value(), vc.value()});
    }

    auto bs_v = r.read_u32();
    if (!bs_v || bs_v.value() > 10000000u || !r.skip(static_cast<size_t>(bs_v.value()) * 40u)) {
        return Result<MeshAsset>::fail(ErrorCode::FormatError, "Truncated Mesh blendshape verts");
    }
    auto bs_s = r.read_u32();
    if (!bs_s || bs_s.value() > 65536u || !r.skip(static_cast<size_t>(bs_s.value()) * 12u)) {
        return Result<MeshAsset>::fail(ErrorCode::FormatError, "Truncated Mesh blendshapes");
    }
    auto bs_c = r.read_u32();
    if (!bs_c || bs_c.value() > 65536u) {
        return Result<MeshAsset>::fail(ErrorCode::FormatError, "Invalid Mesh blendshape channels");
    }
    for (uint32_t i = 0; i < bs_c.value(); ++i) {
        if (!r.read_aligned_string() || !r.skip(12u)) {
            return Result<MeshAsset>::fail(ErrorCode::FormatError, "Truncated Mesh blendshape ch");
        }
    }
    auto bs_w = r.read_u32();
    if (!bs_w || bs_w.value() > 1000000u || !r.skip(static_cast<size_t>(bs_w.value()) * 4u)) {
        return Result<MeshAsset>::fail(ErrorCode::FormatError, "Truncated Mesh blendshape weights");
    }

    auto bp_cnt = r.read_u32();
    if (!bp_cnt || bp_cnt.value() > 65536u || !r.skip(static_cast<size_t>(bp_cnt.value()) * 64u)) {
        return Result<MeshAsset>::fail(ErrorCode::FormatError, "Truncated Mesh bind poses");
    }
    auto bh_cnt = r.read_u32();
    if (!bh_cnt || bh_cnt.value() > 65536u || !r.skip(static_cast<size_t>(bh_cnt.value()) * 4u)) {
        return Result<MeshAsset>::fail(ErrorCode::FormatError, "Truncated Mesh bone hashes");
    }
    if (!r.skip(4u)) {
        return Result<MeshAsset>::fail(ErrorCode::FormatError, "Truncated Mesh root bone hash");
    }
    if (version_at_least(version, 2019u, 1u)) {
        auto ba_cnt = r.read_u32();
        if (!ba_cnt || ba_cnt.value() > 65536u || !r.skip(static_cast<size_t>(ba_cnt.value()) * 24u)) {
            return Result<MeshAsset>::fail(ErrorCode::FormatError, "Truncated Mesh bones AABB");
        }
        auto vw_cnt = r.read_u32();
        if (!vw_cnt || vw_cnt.value() > 10000000u || !r.skip(static_cast<size_t>(vw_cnt.value()) * 4u)) {
            return Result<MeshAsset>::fail(ErrorCode::FormatError, "Truncated Mesh bone weights");
        }
    }

    if (!r.skip(4u)) {
        return Result<MeshAsset>::fail(ErrorCode::FormatError, "Truncated Mesh flags");
    }
    auto idx_fmt_r = r.read_i32();
    auto idx_sz_r = r.read_u32();
    if (!idx_fmt_r || !idx_sz_r || idx_sz_r.value() > 64u * 1024u * 1024u) {
        return Result<MeshAsset>::fail(ErrorCode::FormatError, "Invalid Mesh index buffer");
    }
    out.index_format = idx_fmt_r.value();
    auto idx_bytes_r = r.read_bytes(idx_sz_r.value());
    if (!idx_bytes_r || !r.align(4u)) {
        return Result<MeshAsset>::fail(ErrorCode::FormatError, "Truncated Mesh index buffer");
    }
    out.index_buffer.assign(idx_bytes_r.value().begin(), idx_bytes_r.value().end());

    if (!version_at_least(version, 2018u, 2u)) {
        auto sk_cnt = r.read_u32();
        if (!sk_cnt || !r.skip(static_cast<size_t>(sk_cnt.value()) * 32u)) {
            return Result<MeshAsset>::fail(ErrorCode::FormatError, "Truncated Mesh skin weights");
        }
    }
    if (!version_at_least(version, 2018u, 1u)) {
        if (!r.skip(4u)) {
            return Result<MeshAsset>::fail(ErrorCode::FormatError, "Truncated Mesh CurrentChannels");
        }
    }
    auto vc_r = r.read_u32();
    auto ch_cnt = r.read_u32();
    if (!vc_r || !ch_cnt || ch_cnt.value() > 32u) {
        return Result<MeshAsset>::fail(ErrorCode::FormatError, "Invalid Mesh VertexData header");
    }
    out.vertex_count = vc_r.value();
    out.channels.reserve(ch_cnt.value());
    for (uint32_t i = 0; i < ch_cnt.value(); ++i) {
        auto cb = r.read_bytes(4u);
        if (!cb) {
            return Result<MeshAsset>::fail(ErrorCode::FormatError, "Truncated Mesh channel info");
        }
        out.channels.push_back(MeshChannelDesc{cb.value()[0], cb.value()[1], cb.value()[2], cb.value()[3]});
    }
    auto vd_sz = r.read_u32();
    if (!vd_sz || vd_sz.value() > 128u * 1024u * 1024u) {
        return Result<MeshAsset>::fail(ErrorCode::FormatError, "Invalid Mesh vertex data size");
    }
    auto vd_bytes = r.read_bytes(vd_sz.value());
    if (!vd_bytes || !r.align(4u)) {
        return Result<MeshAsset>::fail(ErrorCode::FormatError, "Truncated Mesh vertex data");
    }
    out.inline_vertex_data.assign(vd_bytes.value().begin(), vd_bytes.value().end());

    if (out.inline_vertex_data.empty() && out.vertex_count > 0u) {
        bool ok_skip = skip_packed_bit_vector_float(r) &&
                       skip_packed_bit_vector_float(r) &&
                       skip_packed_bit_vector_float(r) &&
                       skip_packed_bit_vector_float(r) &&
                       skip_packed_bit_vector_int(r) &&
                       skip_packed_bit_vector_int(r) &&
                       skip_packed_bit_vector_int(r) &&
                       skip_packed_bit_vector_float(r) &&
                       skip_packed_bit_vector_int(r) &&
                       skip_packed_bit_vector_int(r);
        if (ok_skip && r.skip(4u + 24u + 4u)) {
            if (version_at_least(version, 2022u, 1u)) (void)r.skip(4u);
            auto skip_u8_vec = [&]() -> bool {
                auto sz = r.read_u32();
                return sz && r.skip(sz.value()) && r.align(4u);
            };
            if (skip_u8_vec() && skip_u8_vec() && r.skip(8u)) {
                (void)r.align(4u);
                if (version_at_least(version, 2020u, 1u)) {
                    auto off = r.read_u64();
                    auto sz = r.read_u32();
                    auto sp = r.read_aligned_string();
                    if (off && sz && sp) out.stream_data = StreamingInfo{off.value(), sz.value(), sp.value()};
                } else {
                    auto off = r.read_u32();
                    auto sz = r.read_u32();
                    auto sp = r.read_aligned_string();
                    if (off && sz && sp) out.stream_data = StreamingInfo{off.value(), sz.value(), sp.value()};
                }
            }
        }
    }
    return Result<MeshAsset>::ok(std::move(out));
}

void unpack_mesh_asset_geometry(const MeshAsset& mesh, std::span<const uint8_t> vertex_bytes,
                                const UnityVersion& version, std::vector<Vec3>& out_positions,
                                std::vector<Vec2>& out_uvs, std::vector<Color>& out_colors,
                                std::vector<uint32_t>& out_indices,
                                std::vector<std::pair<uint32_t, uint32_t>>* out_submesh_ranges) {
    out_positions.clear();
    out_uvs.clear();
    out_colors.clear();
    out_indices.clear();
    if (out_submesh_ranges) out_submesh_ranges->clear();
    if (mesh.vertex_count == 0u || vertex_bytes.empty() || mesh.channels.empty()) return;

    const bool v2019_plus = version_at_least(version, 2019u, 1u);
    uint32_t stream_stride[4]{};
    for (const auto& ch : mesh.channels) {
        const uint8_t dim = ch.dimension & 0x0Fu;
        if (dim == 0u || ch.stream >= 4u) continue;
        const uint32_t end_off =
            static_cast<uint32_t>(ch.offset) + dim * vertex_format_comp_bytes(ch.format, v2019_plus);
        if (end_off > stream_stride[ch.stream]) stream_stride[ch.stream] = end_off;
    }
    size_t stream_base[4]{};
    size_t cursor = 0u;
    for (int s = 0; s < 4; ++s) {
        if (cursor != 0u) cursor = (cursor + 15u) & ~static_cast<size_t>(15u);
        stream_base[s] = cursor;
        cursor += static_cast<size_t>(stream_stride[s]) * static_cast<size_t>(mesh.vertex_count);
    }

    const MeshChannelDesc* ch_pos = (mesh.channels.size() > 0u) ? &mesh.channels[0] : nullptr;
    const MeshChannelDesc* ch_col = (mesh.channels.size() > 3u) ? &mesh.channels[3] : nullptr;
    const MeshChannelDesc* ch_uv0 = (mesh.channels.size() > 4u) ? &mesh.channels[4] : nullptr;
    if (!ch_pos || (ch_pos->dimension & 0x0Fu) < 2u || ch_pos->stream >= 4u) return;

    const uint32_t vc = mesh.vertex_count;
    const uint32_t pos_stride = stream_stride[ch_pos->stream];
    if (pos_stride == 0u ||
        stream_base[ch_pos->stream] + static_cast<size_t>(pos_stride) * vc > vertex_bytes.size()) {
        return;
    }

    out_positions.resize(vc);
    const uint32_t pos_cb = vertex_format_comp_bytes(ch_pos->format, v2019_plus);
    const uint8_t pos_dim = ch_pos->dimension & 0x0Fu;
    for (uint32_t i = 0; i < vc; ++i) {
        const uint8_t* p = vertex_bytes.data() + stream_base[ch_pos->stream] +
                           static_cast<size_t>(i) * pos_stride + ch_pos->offset;
        const float x = read_vertex_comp_float(p, ch_pos->format, v2019_plus);
        const float y = read_vertex_comp_float(p + pos_cb, ch_pos->format, v2019_plus);
        const float z = (pos_dim >= 3u)
                            ? read_vertex_comp_float(p + 2u * pos_cb, ch_pos->format, v2019_plus)
                            : 0.0f;
        out_positions[i] = Vec3{x, y, z};
    }

    if (ch_uv0 && (ch_uv0->dimension & 0x0Fu) >= 2u && ch_uv0->stream < 4u) {
        const uint32_t uv_stride = stream_stride[ch_uv0->stream];
        const uint32_t uv_cb = vertex_format_comp_bytes(ch_uv0->format, v2019_plus);
        if (uv_stride > 0u &&
            stream_base[ch_uv0->stream] + static_cast<size_t>(uv_stride) * vc <=
                vertex_bytes.size()) {
            out_uvs.resize(vc);
            for (uint32_t i = 0; i < vc; ++i) {
                const uint8_t* p = vertex_bytes.data() + stream_base[ch_uv0->stream] +
                                   static_cast<size_t>(i) * uv_stride + ch_uv0->offset;
                out_uvs[i] = Vec2{read_vertex_comp_float(p, ch_uv0->format, v2019_plus),
                                  read_vertex_comp_float(p + uv_cb, ch_uv0->format, v2019_plus)};
            }
        }
    }

    if (ch_col && (ch_col->dimension & 0x0Fu) >= 3u && ch_col->stream < 4u) {
        const uint32_t c_stride = stream_stride[ch_col->stream];
        const uint32_t c_cb = vertex_format_comp_bytes(ch_col->format, v2019_plus);
        const uint8_t c_dim = ch_col->dimension & 0x0Fu;
        if (c_stride > 0u &&
            stream_base[ch_col->stream] + static_cast<size_t>(c_stride) * vc <=
                vertex_bytes.size()) {
            out_colors.resize(vc);
            for (uint32_t i = 0; i < vc; ++i) {
                const uint8_t* p = vertex_bytes.data() + stream_base[ch_col->stream] +
                                   static_cast<size_t>(i) * c_stride + ch_col->offset;
                const float cr = read_vertex_comp_float(p, ch_col->format, v2019_plus);
                const float cg = read_vertex_comp_float(p + c_cb, ch_col->format, v2019_plus);
                const float cb = read_vertex_comp_float(p + 2u * c_cb, ch_col->format, v2019_plus);
                const float ca = (c_dim >= 4u)
                                     ? read_vertex_comp_float(p + 3u * c_cb, ch_col->format,
                                                              v2019_plus)
                                     : 1.0f;
                out_colors[i] = Color{cr, cg, cb, ca};
            }
        }
    }

    const size_t idx_elem = (mesh.index_format == 1) ? 4u : 2u;
    auto push_indices_range = [&](size_t byte_off, uint32_t count, uint32_t base_v) {
        if (byte_off + static_cast<size_t>(count) * idx_elem > mesh.index_buffer.size()) return;
        for (uint32_t k = 0; k < count; ++k) {
            uint32_t idx = 0u;
            if (idx_elem == 4u) {
                std::memcpy(&idx, mesh.index_buffer.data() + byte_off + static_cast<size_t>(k) * 4u,
                            4u);
            } else {
                uint16_t idx16 = 0u;
                std::memcpy(&idx16,
                            mesh.index_buffer.data() + byte_off + static_cast<size_t>(k) * 2u, 2u);
                idx = idx16;
            }
            idx += base_v;
            if (idx < vc) out_indices.push_back(idx);
        }
    };
    if (!mesh.sub_meshes.empty()) {
        for (const auto& sm : mesh.sub_meshes) {
            const uint32_t start = static_cast<uint32_t>(out_indices.size());
            if (sm.topology == 0 && sm.index_count >= 3u) {
                push_indices_range(sm.first_byte, sm.index_count, sm.base_vertex);
            }
            if (out_submesh_ranges) {
                out_submesh_ranges->emplace_back(
                    start, static_cast<uint32_t>(out_indices.size()) - start);
            }
        }
    } else if (mesh.index_buffer.size() >= idx_elem * 3u) {
        const uint32_t start = static_cast<uint32_t>(out_indices.size());
        push_indices_range(0u, static_cast<uint32_t>(mesh.index_buffer.size() / idx_elem), 0u);
        if (out_submesh_ranges) {
            out_submesh_ranges->emplace_back(start,
                                             static_cast<uint32_t>(out_indices.size()) - start);
        }
    }
}

Result<SpriteMaskAsset> decode_sprite_mask(std::span<const uint8_t> payload,
                                           const UnityVersion& version, bool big_endian) {
    // Public Unity SpriteMask (class_id 331) inherits Renderer (same header prefix as
    // SpriteRenderer through m_SortingOrder) followed by:
    //   m_Sprite(PPtr), m_MaskAlphaCutoff(f32),
    //   m_FrontSortingLayerID(i32), m_BackSortingLayerID(i32),
    //   m_FrontSortingLayer(i16), m_BackSortingLayer(i16),
    //   m_FrontSortingOrder(i16), m_BackSortingOrder(i16),
    //   m_IsCustomRangeActive(u8), align(4).
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    auto go_r = read_pptr(r);
    auto en_r = read_bool(r);
    if (!go_r || !en_r) {
        return Result<SpriteMaskAsset>::fail(ErrorCode::FormatError,
                                             "Truncated SpriteMask header");
    }
    if (!skip_renderer_flags_and_mask(r, version)) {
        return Result<SpriteMaskAsset>::fail(ErrorCode::FormatError,
                                             "Truncated SpriteMask flags/mask");
    }
    // m_LightmapIndex(2) + m_LightmapIndexDynamic(2) + 2*Vec4(32).
    if (!r.skip(36u)) {
        return Result<SpriteMaskAsset>::fail(ErrorCode::FormatError,
                                             "Truncated SpriteMask lightmap data");
    }
    auto mat_count_r = r.read_u32();
    if (!mat_count_r || mat_count_r.value() > 1024u) {
        return Result<SpriteMaskAsset>::fail(ErrorCode::FormatError,
                                             "Invalid SpriteMask material count");
    }
    if (!r.skip(static_cast<size_t>(mat_count_r.value()) * 12u)) {
        return Result<SpriteMaskAsset>::fail(ErrorCode::FormatError,
                                             "Truncated SpriteMask materials");
    }
    // m_StaticBatchInfo(4) + m_StaticBatchRoot(12) + m_ProbeAnchor(12) +
    // m_LightProbeVolumeOverride(12) + m_SortingLayerID(4) + m_SortingLayer(2) + m_SortingOrder(2).
    if (!r.skip(4u + 12u + 12u + 12u + 4u + 2u + 2u)) {
        return Result<SpriteMaskAsset>::fail(ErrorCode::FormatError,
                                             "Truncated SpriteMask renderer tail");
    }
    auto sprite_r = read_pptr(r);
    if (!sprite_r) {
        return Result<SpriteMaskAsset>::fail(ErrorCode::FormatError,
                                             "Truncated SpriteMask sprite PPtr");
    }
    SpriteMaskAsset out{};
    out.game_object = go_r.value();
    out.enabled = en_r.value();
    out.sprite = sprite_r.value();
    if (auto cut = r.read_f32(); cut && std::isfinite(cut.value())) {
        out.alpha_cutoff = cut.value();
    }
    if (auto fl = r.read_i32(); fl) out.front_sorting_layer_id = fl.value();
    if (auto bl = r.read_i32(); bl) out.back_sorting_layer_id = bl.value();
    (void)r.skip(4u); // m_FrontSortingLayer(i16) + m_BackSortingLayer(i16)
    auto read_i16 = [&]() -> std::optional<int16_t> {
        auto b = r.read_bytes(2u);
        if (!b) return std::nullopt;
        const auto s = b.value();
        const uint16_t u = big_endian ? static_cast<uint16_t>((s[0] << 8u) | s[1])
                                      : static_cast<uint16_t>(s[0] | (s[1] << 8u));
        return static_cast<int16_t>(u);
    };
    if (auto fo = read_i16(); fo) out.front_sorting_order = fo.value();
    if (auto bo = read_i16(); bo) out.back_sorting_order = bo.value();
    if (auto cr = read_bool(r); cr) out.is_custom_range_active = cr.value();
    return Result<SpriteMaskAsset>::ok(std::move(out));
}

Result<BuildSettingsAsset> decode_build_settings(std::span<const uint8_t> payload,
                                                 bool big_endian) {
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    auto count_r = r.read_u32();
    if (!count_r || count_r.value() > 10000u) {
        return Result<BuildSettingsAsset>::fail(ErrorCode::FormatError,
                                                "Invalid BuildSettings scene count");
    }
    BuildSettingsAsset out{};
    out.scenes.reserve(count_r.value());
    for (uint32_t i = 0; i < count_r.value(); ++i) {
        auto s = r.read_aligned_string();
        if (!s) {
            return Result<BuildSettingsAsset>::fail(s.error().code, s.error().message);
        }
        out.scenes.push_back(s.value());
    }
    return Result<BuildSettingsAsset>::ok(std::move(out));
}

Result<ResourceManagerAsset> decode_resource_manager(std::span<const uint8_t> payload,
                                                     bool big_endian) {
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    auto count_r = r.read_u32();
    if (!count_r || count_r.value() > kMaxArrayCount) {
        return Result<ResourceManagerAsset>::fail(ErrorCode::FormatError,
                                                  "Invalid ResourceManager entry count");
    }
    ResourceManagerAsset out{};
    out.entries.reserve(count_r.value());
    for (uint32_t i = 0; i < count_r.value(); ++i) {
        auto path_r = r.read_aligned_string();
        auto pptr_r = read_pptr(r);
        if (!path_r || !pptr_r) {
            return Result<ResourceManagerAsset>::fail(ErrorCode::FormatError,
                                                      "Truncated ResourceManager entry");
        }
        out.entries.emplace_back(path_r.value(), pptr_r.value());
    }
    return Result<ResourceManagerAsset>::ok(std::move(out));
}

Result<MonoScriptAsset> decode_mono_script(std::span<const uint8_t> payload, bool big_endian) {
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    auto name_r = r.read_aligned_string();
    auto exec_r = r.read_i32();
    auto prop_hash_r = r.read_bytes(16); // Hash128 m_PropertiesHash
    auto class_r = r.read_aligned_string();
    auto ns_r = r.read_aligned_string();
    auto asm_r = r.read_aligned_string();
    if (!name_r || !exec_r || !prop_hash_r || !class_r || !ns_r || !asm_r) {
        return Result<MonoScriptAsset>::fail(ErrorCode::FormatError, "Truncated MonoScript");
    }
    MonoScriptAsset out{};
    out.name = name_r.value();
    out.execution_order = exec_r.value();
    out.class_name = class_r.value();
    out.namespace_name = ns_r.value();
    out.assembly_name = asm_r.value();
    return Result<MonoScriptAsset>::ok(std::move(out));
}

Result<TextAssetData> decode_text_asset(std::span<const uint8_t> payload, bool big_endian) {
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    auto name_r = r.read_aligned_string();
    auto len_r = r.read_u32();
    if (!name_r || !len_r) {
        return Result<TextAssetData>::fail(ErrorCode::FormatError, "Truncated TextAsset header");
    }
    auto data_r = r.read_bytes(len_r.value());
    if (!data_r) {
        return Result<TextAssetData>::fail(data_r.error().code, data_r.error().message);
    }
    TextAssetData out{};
    out.name = name_r.value();
    out.script.assign(data_r.value().begin(), data_r.value().end());
    return Result<TextAssetData>::ok(std::move(out));
}

Result<Texture2DMeta> decode_texture2d_meta(std::span<const uint8_t> payload,
                                            const UnityVersion& version, bool big_endian) {
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    Texture2DMeta out{};

    auto name_r = r.read_aligned_string();
    // Unity 6000.x removed m_ForcedFallbackFormat/m_DownscaleFallback (leaving only the aligned
    // m_IsAlphaChannelOptional flag before m_Width). In 2020.2..2022.3, m_DownscaleFallback (1B)
    // and m_IsAlphaChannelOptional (1B) are packed consecutively BEFORE a single 4-byte align.
    // Verified black-box on 2022.3.62f3c1 (Dot Tile sharedassets0.assets#4/#7) and 6000.3.11f1.
    if (!version_at_least(version, 6000, 0)) {
        auto forced_fb_r = r.read_i32();
        auto downscale_fb_r = read_bool(r);
        if (!forced_fb_r || !downscale_fb_r) {
            return Result<Texture2DMeta>::fail(ErrorCode::FormatError,
                                               "Truncated Texture2D fallback fields");
        }
    }
    if (version_at_least(version, 2020, 2)) {
        auto alpha_trans_r = read_bool(r);
        if (!alpha_trans_r) {
            return Result<Texture2DMeta>::fail(alpha_trans_r.error().code,
                                               alpha_trans_r.error().message);
        }
    }
    if (auto a = r.align(4); !a) {
        return Result<Texture2DMeta>::fail(a.error().code, a.error().message);
    }
    auto width_r = r.read_i32();
    auto height_r = r.read_i32();
    auto complete_sz_r = r.read_u32();
    if (version_at_least(version, 2020, 1)) {
        auto mips_stripped_r = r.read_i32();
        if (!mips_stripped_r) {
            return Result<Texture2DMeta>::fail(mips_stripped_r.error().code,
                                               mips_stripped_r.error().message);
        }
    }
    auto fmt_r = r.read_i32();
    auto mip_count_r = r.read_i32();
    auto readable_r = read_bool(r);
    if (!name_r || !width_r || !height_r || !complete_sz_r || !fmt_r || !mip_count_r ||
        !readable_r) {
        return Result<Texture2DMeta>::fail(ErrorCode::FormatError,
                                           "Truncated Texture2D metadata");
    }

    // m_IsPreProcessed was introduced in Unity 2019.3. In 2018.2..2019.2, m_IsReadable (1B)
    // shares the same 4-byte aligned slot with m_StreamingMipmaps (1B) immediately before
    // m_StreamingMipmapsPriority (i32). Verified black-box on 2018.2.19f1 (14/14 Texture2D).
    if (version_at_least(version, 2019, 3)) {
        auto is_pre_processed_r = read_bool(r);
        auto ignore_mipmap_limit_r =
            version_at_least(version, 2022, 2) ? read_bool(r) : Result<bool>::ok(false);
        if (!is_pre_processed_r || !ignore_mipmap_limit_r) {
            return Result<Texture2DMeta>::fail(ErrorCode::FormatError,
                                               "Truncated Texture2D flags");
        }
        if (auto a = r.align(4); !a) {
            return Result<Texture2DMeta>::fail(a.error().code, a.error().message);
        }
        if (version_at_least(version, 2022, 2)) {
            if (auto s = r.read_aligned_string(); !s) { // m_MipmapLimitGroupName
                return Result<Texture2DMeta>::fail(s.error().code, s.error().message);
            }
        }
        if (auto s = r.skip(4); !s) { // m_StreamingMipmaps bool + pad
            return Result<Texture2DMeta>::fail(s.error().code, s.error().message);
        }
        if (auto s = r.skip(4); !s) { // m_StreamingMipmapsPriority
            return Result<Texture2DMeta>::fail(s.error().code, s.error().message);
        }
    } else if (version_at_least(version, 2018, 2)) {
        if (auto s = r.skip(1); !s) { // m_StreamingMipmaps
            return Result<Texture2DMeta>::fail(s.error().code, s.error().message);
        }
        if (auto a = r.align(4); !a) {
            return Result<Texture2DMeta>::fail(a.error().code, a.error().message);
        }
        if (auto s = r.skip(4); !s) { // m_StreamingMipmapsPriority
            return Result<Texture2DMeta>::fail(s.error().code, s.error().message);
        }
    } else {
        if (auto a = r.align(4); !a) {
            return Result<Texture2DMeta>::fail(a.error().code, a.error().message);
        }
    }

    // m_ImageCount (i32), m_TextureDimension (i32), GLTextureSettings (24 bytes),
    // m_LightmapFormat (i32), m_ColorSpace (i32).
    if (auto s = r.skip(8); !s) { // imageCount + textureDimension
        return Result<Texture2DMeta>::fail(s.error().code, s.error().message);
    }
    // GLTextureSettings: FilterMode, Aniso, MipBias, WrapU, WrapV, WrapW (6 * 4 = 24 bytes since 2017.x)
    if (auto s = r.skip(24); !s) {
        return Result<Texture2DMeta>::fail(s.error().code, s.error().message);
    }
    if (auto s = r.skip(8); !s) { // m_LightmapFormat + m_ColorSpace
        return Result<Texture2DMeta>::fail(s.error().code, s.error().message);
    }
    if (version_at_least(version, 2020, 2)) {
        // m_PlatformBlob byte array (length-prefixed aligned 4)
        auto blob_len_r = r.read_u32();
        if (!blob_len_r) {
            return Result<Texture2DMeta>::fail(blob_len_r.error().code, blob_len_r.error().message);
        }
        if (auto s = r.skip(blob_len_r.value()); !s) {
            return Result<Texture2DMeta>::fail(s.error().code, s.error().message);
        }
        if (auto a = r.align(4); !a) {
            return Result<Texture2DMeta>::fail(a.error().code, a.error().message);
        }
    }

    auto img_data_len_r = r.read_u32();
    if (!img_data_len_r) {
        return Result<Texture2DMeta>::fail(img_data_len_r.error().code,
                                           img_data_len_r.error().message);
    }
    const size_t img_data_offset = r.position();
    if (auto s = r.skip(img_data_len_r.value()); !s) {
        return Result<Texture2DMeta>::fail(s.error().code, s.error().message);
    }
    if (auto a = r.align(4); !a) {
        return Result<Texture2DMeta>::fail(a.error().code, a.error().message);
    }

    // StreamingInfo: offset (u64 since 2020.1, else u32), size (u32), path (aligned string)
    uint64_t stream_offset = 0;
    if (version_at_least(version, 2020, 1)) {
        auto off_r = r.read_u64();
        if (!off_r) {
            return Result<Texture2DMeta>::fail(off_r.error().code, off_r.error().message);
        }
        stream_offset = off_r.value();
    } else {
        auto off_r = r.read_u32();
        if (!off_r) {
            return Result<Texture2DMeta>::fail(off_r.error().code, off_r.error().message);
        }
        stream_offset = off_r.value();
    }
    auto stream_sz_r = r.read_u32();
    auto stream_path_r = r.read_aligned_string();
    if (!stream_sz_r || !stream_path_r) {
        return Result<Texture2DMeta>::fail(ErrorCode::FormatError,
                                           "Truncated Texture2D StreamingInfo");
    }

    out.name = name_r.value();
    out.width = width_r.value();
    out.height = height_r.value();
    out.complete_image_size = complete_sz_r.value();
    out.texture_format = fmt_r.value();
    out.mip_count = mip_count_r.value();
    out.is_readable = readable_r.value();
    out.image_data_offset = img_data_offset;
    out.image_data_size = img_data_len_r.value();
    out.stream_data = StreamingInfo{stream_offset, stream_sz_r.value(), stream_path_r.value()};
    return Result<Texture2DMeta>::ok(std::move(out));
}

Result<AudioClipMeta> decode_audio_clip_meta(std::span<const uint8_t> payload, bool big_endian) {
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    auto name_r = r.read_aligned_string();
    auto load_type_r = r.read_i32();
    auto channels_r = r.read_i32();
    auto freq_r = r.read_i32();
    auto bps_r = r.read_i32();
    auto len_r = r.read_f32();
    auto tracker_r = read_bool(r);
    if (auto a = r.align(4); !a) {
        return Result<AudioClipMeta>::fail(a.error().code, a.error().message);
    }
    auto subsound_r = r.read_i32();
    auto preload_r = read_bool(r);
    auto bg_r = read_bool(r);
    auto legacy3d_r = read_bool(r);
    if (auto a = r.align(4); !a) {
        return Result<AudioClipMeta>::fail(a.error().code, a.error().message);
    }
    auto src_r = r.read_aligned_string();
    auto off_r = r.read_u64();
    auto sz_r = r.read_u64();
    auto comp_r = r.read_i32();
    if (!name_r || !load_type_r || !channels_r || !freq_r || !bps_r || !len_r || !tracker_r ||
        !subsound_r || !preload_r || !bg_r || !legacy3d_r || !src_r || !off_r || !sz_r || !comp_r) {
        return Result<AudioClipMeta>::fail(ErrorCode::FormatError,
                                           "Truncated AudioClip metadata");
    }
    AudioClipMeta out{};
    out.name = name_r.value();
    out.load_type = load_type_r.value();
    out.channels = channels_r.value();
    out.frequency = freq_r.value();
    out.bits_per_sample = bps_r.value();
    out.length_seconds = len_r.value();
    out.is_tracker_format = tracker_r.value();
    out.subsound_index = subsound_r.value();
    out.preload_audio_data = preload_r.value();
    out.load_in_background = bg_r.value();
    out.legacy_3d = legacy3d_r.value();
    out.resource_source = src_r.value();
    out.resource_offset = off_r.value();
    out.resource_size = sz_r.value();
    out.compression_format = comp_r.value();
    return Result<AudioClipMeta>::ok(std::move(out));
}

Result<MaterialAsset> decode_material(std::span<const uint8_t> payload,
                                      const UnityVersion& version, bool big_endian) {
    // Public Unity Material (class_id 21) serialized layout (verified black-box on Unity 6000.3):
    //   m_Name, m_Shader(PPtr), keywords (vector<string>*2 on 2021.2+, string before),
    //   m_LightmapFlags(u32), m_EnableInstancingVariants(bool), m_DoubleSidedGI(bool), align(4),
    //   m_CustomRenderQueue(i32), stringTagMap(vector<pair<string,string>>),
    //   disabledShaderPasses(vector<string>), m_SavedProperties.m_TexEnvs(vector<pair<string,TexEnv>>).
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    MaterialAsset out;
    auto name_r = r.read_aligned_string();
    auto shader_r = read_pptr(r);
    if (!name_r || !shader_r) {
        return Result<MaterialAsset>::fail(ErrorCode::FormatError, "Truncated Material header");
    }
    out.name = std::move(name_r.value());
    out.shader = shader_r.value();

    const bool has_split_keywords =
        (version.major > 2021) || (version.major == 2021 && version.minor >= 2);
    if (has_split_keywords) {
        for (int pass = 0; pass < 2; ++pass) {
            auto kw_cnt = r.read_u32();
            if (!kw_cnt || kw_cnt.value() > 10000u) {
                return Result<MaterialAsset>::fail(ErrorCode::FormatError,
                                                   "Invalid Material keyword count");
            }
            for (uint32_t i = 0; i < kw_cnt.value(); ++i) {
                if (!r.read_aligned_string()) {
                    return Result<MaterialAsset>::fail(ErrorCode::FormatError,
                                                       "Truncated Material keyword");
                }
            }
        }
    } else if (!r.read_aligned_string()) {
        return Result<MaterialAsset>::fail(ErrorCode::FormatError,
                                           "Truncated Material shader keywords");
    }

    auto lm_flags = r.read_u32();
    auto inst_var = read_bool(r);
    auto dbl_gi = read_bool(r);
    const bool aligned = static_cast<bool>(r.align(4u));
    auto custom_rq = r.read_i32();
    if (!lm_flags || !inst_var || !dbl_gi || !aligned || !custom_rq) {
        return Result<MaterialAsset>::fail(ErrorCode::FormatError,
                                           "Truncated Material flags/queue");
    }
    out.custom_render_queue = custom_rq.value();
    auto tag_cnt = r.read_u32();
    if (!tag_cnt || tag_cnt.value() > 10000u) {
        return Result<MaterialAsset>::fail(ErrorCode::FormatError, "Invalid Material tag count");
    }
    for (uint32_t i = 0; i < tag_cnt.value(); ++i) {
        if (!r.read_aligned_string() || !r.read_aligned_string()) {
            return Result<MaterialAsset>::fail(ErrorCode::FormatError,
                                               "Truncated Material tag entry");
        }
    }
    auto pass_cnt = r.read_u32();
    if (!pass_cnt || pass_cnt.value() > 10000u) {
        return Result<MaterialAsset>::fail(ErrorCode::FormatError,
                                           "Invalid Material disabled pass count");
    }
    for (uint32_t i = 0; i < pass_cnt.value(); ++i) {
        if (!r.read_aligned_string()) {
            return Result<MaterialAsset>::fail(ErrorCode::FormatError,
                                               "Truncated Material disabled pass");
        }
    }
    auto tex_cnt = r.read_u32();
    if (!tex_cnt || tex_cnt.value() > 10000u) {
        return Result<MaterialAsset>::fail(ErrorCode::FormatError, "Invalid Material TexEnv count");
    }
    out.tex_envs.reserve(tex_cnt.value());
    for (uint32_t i = 0; i < tex_cnt.value(); ++i) {
        auto tn = r.read_aligned_string();
        auto pp = read_pptr(r);
        auto sc = read_vec2(r);
        auto of = read_vec2(r);
        if (!tn || !pp || !sc || !of) {
            return Result<MaterialAsset>::fail(ErrorCode::FormatError,
                                               "Truncated Material TexEnv entry");
        }
        out.tex_envs.push_back(MaterialTexEnv{std::move(tn.value()), pp.value(), sc.value(),
                                              of.value()});
    }
    // Optional trailing m_SavedProperties maps: m_Ints (Unity 2021.1+), m_Floats, m_Colors.
    const bool has_ints =
        (version.major > 2021) || (version.major == 2021 && version.minor >= 1);
    if (has_ints && r.remaining() >= 4u) {
        if (auto int_cnt = r.read_u32(); int_cnt && int_cnt.value() <= 10000u) {
            out.ints.reserve(int_cnt.value());
            for (uint32_t i = 0; i < int_cnt.value(); ++i) {
                auto kn = r.read_aligned_string();
                auto kv = r.read_i32();
                if (!kn || !kv) {
                    out.ints.clear();
                    return Result<MaterialAsset>::ok(std::move(out));
                }
                out.ints.emplace_back(std::move(kn.value()), kv.value());
            }
        }
    }
    if (r.remaining() >= 4u) {
        if (auto flt_cnt = r.read_u32(); flt_cnt && flt_cnt.value() <= 10000u) {
            out.floats.reserve(flt_cnt.value());
            for (uint32_t i = 0; i < flt_cnt.value(); ++i) {
                auto kn = r.read_aligned_string();
                auto kv = r.read_f32();
                if (!kn || !kv) {
                    out.floats.clear();
                    return Result<MaterialAsset>::ok(std::move(out));
                }
                out.floats.emplace_back(std::move(kn.value()), kv.value());
            }
        }
    }
    if (r.remaining() >= 4u) {
        if (auto col_cnt = r.read_u32(); col_cnt && col_cnt.value() <= 10000u) {
            out.colors.reserve(col_cnt.value());
            for (uint32_t i = 0; i < col_cnt.value(); ++i) {
                auto kn = r.read_aligned_string();
                auto cr = r.read_f32();
                auto cg = r.read_f32();
                auto cb = r.read_f32();
                auto ca = r.read_f32();
                if (!kn || !cr || !cg || !cb || !ca) {
                    out.colors.clear();
                    return Result<MaterialAsset>::ok(std::move(out));
                }
                out.colors.emplace_back(std::move(kn.value()),
                                        Color{cr.value(), cg.value(), cb.value(), ca.value()});
            }
        }
    }
    return Result<MaterialAsset>::ok(std::move(out));
}

Result<FontAsset> decode_font(std::span<const uint8_t> payload, bool big_endian) {
    // Public Unity Font (class_id 128) serialized layout (verified black-box on Unity 6000.3):
    //   m_Name, m_LineSpacing(f32), m_DefaultMaterial(PPtr), m_FontSize(f32), m_Texture(PPtr),
    //   m_AsciiStartOffset(i32), m_Tracking(f32), m_CharacterSpacing(i32), m_CharacterPadding(i32),
    //   m_ConvertCase(i32), m_CharacterRects(vec<44B>), m_KerningValues(vec<8B>),
    //   m_PixelScale(f32), m_FontData(vec<u8>, align4), optional m_Ascent/m_Descent/m_DefaultStyle/m_FontNames.
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    FontAsset out;
    auto name_r = r.read_aligned_string();
    auto line_sp_r = r.read_f32();
    auto def_mat_r = read_pptr(r);
    auto font_sz_r = r.read_f32();
    auto tex_r = read_pptr(r);
    if (!name_r || !line_sp_r || !def_mat_r || !font_sz_r || !tex_r) {
        return Result<FontAsset>::fail(ErrorCode::FormatError, "Truncated Font header");
    }
    out.name = std::move(name_r.value());
    out.line_spacing = line_sp_r.value();
    out.font_size = font_sz_r.value();

    if (!r.read_i32() || !r.read_f32() || !r.read_i32() || !r.read_i32() || !r.read_i32()) {
        return Result<FontAsset>::fail(ErrorCode::FormatError, "Truncated Font metrics");
    }
    auto char_cnt = r.read_u32();
    if (!char_cnt || char_cnt.value() > 100000u) {
        return Result<FontAsset>::fail(ErrorCode::FormatError, "Invalid Font CharacterRects count");
    }
    const size_t char_bytes = static_cast<size_t>(char_cnt.value()) * 44u;
    if (r.remaining() < char_bytes || !r.skip(char_bytes)) {
        return Result<FontAsset>::fail(ErrorCode::FormatError, "Truncated Font CharacterRects");
    }
    auto kern_cnt = r.read_u32();
    if (!kern_cnt || kern_cnt.value() > 1000000u) {
        return Result<FontAsset>::fail(ErrorCode::FormatError, "Invalid Font KerningValues count");
    }
    const size_t kern_bytes = static_cast<size_t>(kern_cnt.value()) * 8u;
    if (r.remaining() < kern_bytes || !r.skip(kern_bytes)) {
        return Result<FontAsset>::fail(ErrorCode::FormatError, "Truncated Font KerningValues");
    }
    if (!r.read_f32()) { // m_PixelScale
        return Result<FontAsset>::fail(ErrorCode::FormatError, "Truncated Font pixel scale");
    }
    auto data_len = r.read_u32();
    if (!data_len || data_len.value() > 64u * 1024u * 1024u || r.remaining() < data_len.value()) {
        return Result<FontAsset>::fail(ErrorCode::FormatError, "Invalid Font m_FontData size");
    }
    if (data_len.value() > 0u) {
        auto span = r.read_bytes(data_len.value());
        if (!span) {
            return Result<FontAsset>::fail(ErrorCode::FormatError, "Truncated Font m_FontData");
        }
        out.font_data.assign(span.value().begin(), span.value().end());
    }
    (void)r.align(4u);
    if (r.remaining() >= 16u && r.read_f32() && r.read_f32() && r.read_u32()) {
        if (auto fn_cnt = r.read_u32(); fn_cnt && fn_cnt.value() <= 256u) {
            out.font_names.reserve(fn_cnt.value());
            for (uint32_t i = 0; i < fn_cnt.value(); ++i) {
                auto fn = r.read_aligned_string();
                if (!fn) break;
                out.font_names.push_back(std::move(fn.value()));
            }
        }
    }
    return Result<FontAsset>::ok(std::move(out));
}

Result<TagManagerAsset> decode_tag_manager(std::span<const uint8_t> payload, bool big_endian) {
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    TagManagerAsset out{};
    auto tag_cnt = r.read_u32();
    if (!tag_cnt || tag_cnt.value() > 10000u) {
        return Result<TagManagerAsset>::fail(ErrorCode::FormatError, "Invalid TagManager tag count");
    }
    out.tags.reserve(tag_cnt.value());
    for (uint32_t i = 0; i < tag_cnt.value(); ++i) {
        auto s = r.read_aligned_string();
        if (!s) {
            return Result<TagManagerAsset>::fail(ErrorCode::FormatError, "Truncated TagManager tag");
        }
        out.tags.push_back(std::move(s.value()));
    }
    auto layer_cnt = r.read_u32();
    if (!layer_cnt || layer_cnt.value() > 64u) {
        return Result<TagManagerAsset>::fail(ErrorCode::FormatError,
                                             "Invalid TagManager layer count");
    }
    out.layers.reserve(layer_cnt.value());
    for (uint32_t i = 0; i < layer_cnt.value(); ++i) {
        auto s = r.read_aligned_string();
        if (!s) {
            return Result<TagManagerAsset>::fail(ErrorCode::FormatError,
                                                 "Truncated TagManager layer");
        }
        out.layers.push_back(std::move(s.value()));
    }
    return Result<TagManagerAsset>::ok(std::move(out));
}

const char* texture_format_name(int32_t fmt) noexcept {
    switch (fmt) {
        case 1: return "Alpha8";
        case 2: return "ARGB4444";
        case 3: return "RGB24";
        case 4: return "RGBA32";
        case 5: return "ARGB32";
        case 7: return "RGB565";
        case 10: return "DXT1";
        case 12: return "DXT5";
        case 13: return "RGBA4444";
        case 14: return "BGRA32";
        case 17: return "RGBAHalf";
        case 24: return "BC6H";
        case 25: return "BC7";
        case 28: return "DXT1Crunched";
        case 29: return "DXT5Crunched";
        case 34: return "ETC_RGB4";
        case 45: return "ETC2_RGB";
        case 47: return "ETC2_RGBA8";
        case 48: return "ASTC_4x4";
        case 50: return "ASTC_6x6";
        case 62: return "RG16";
        case 63: return "R8";
        case 64: return "ETC_RGB4Crunched";
        case 65: return "ETC2_RGBA8Crunched";
        default: return "Other";
    }
}

const char* audio_compression_name(int32_t fmt) noexcept {
    switch (fmt) {
        case 0: return "PCM";
        case 1: return "Vorbis";
        case 2: return "ADPCM";
        case 3: return "MP3";
        case 4: return "VAG";
        case 5: return "HEVAG";
        case 6: return "XMA";
        case 7: return "AAC";
        case 8: return "GCADPCM";
        case 9: return "ATRAC9";
        default: return "Other";
    }
}

Result<VideoClipAsset> decode_video_clip(std::span<const uint8_t> payload,
                                         const UnityVersion& version, bool big_endian) {
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    VideoClipAsset out{};

    auto name_r = r.read_aligned_string();
    auto orig_r = r.read_aligned_string();
    auto pw_r = r.read_u32();
    auto ph_r = r.read_u32();
    auto w_r = r.read_u32();
    auto h_r = r.read_u32();
    auto par_n_r = r.read_u32();
    auto par_d_r = r.read_u32();
    auto fps_r = r.read_f64();
    auto fc_r = r.read_u64();
    auto fmt_r = r.read_i32();
    if (!name_r || !orig_r || !pw_r || !ph_r || !w_r || !h_r || !par_n_r || !par_d_r || !fps_r ||
        !fc_r || !fmt_r) {
        return Result<VideoClipAsset>::fail(ErrorCode::FormatError, "Truncated VideoClip header");
    }
    out.name = std::move(name_r.value());
    out.original_path = std::move(orig_r.value());
    out.proxy_width = pw_r.value();
    out.proxy_height = ph_r.value();
    out.width = w_r.value();
    out.height = h_r.value();
    out.pixel_aspect_ratio_num = par_n_r.value() != 0u ? par_n_r.value() : 1u;
    out.pixel_aspect_ratio_den = par_d_r.value() != 0u ? par_d_r.value() : 1u;
    out.frame_rate = fps_r.value();
    out.frame_count = fc_r.value();
    out.format = fmt_r.value();

    auto ch_cnt_r = r.read_u32();
    if (!ch_cnt_r || ch_cnt_r.value() > 1024u) {
        return Result<VideoClipAsset>::fail(ErrorCode::FormatError,
                                            "Invalid VideoClip audio channel count");
    }
    out.audio_channel_counts.reserve(ch_cnt_r.value());
    for (uint32_t i = 0; i < ch_cnt_r.value(); ++i) {
        auto c = read_u16(r);
        if (!c) {
            return Result<VideoClipAsset>::fail(ErrorCode::FormatError,
                                                "Truncated VideoClip audio channel entry");
        }
        out.audio_channel_counts.push_back(c.value());
    }
    if (auto a = r.align(4u); !a) {
        return Result<VideoClipAsset>::fail(ErrorCode::FormatError,
                                            "Truncated VideoClip audio channel padding");
    }

    auto sr_cnt_r = r.read_u32();
    if (!sr_cnt_r || sr_cnt_r.value() > 1024u) {
        return Result<VideoClipAsset>::fail(ErrorCode::FormatError,
                                            "Invalid VideoClip audio sample rate count");
    }
    out.audio_sample_rates.reserve(sr_cnt_r.value());
    for (uint32_t i = 0; i < sr_cnt_r.value(); ++i) {
        auto sr = r.read_u32();
        if (!sr) {
            return Result<VideoClipAsset>::fail(ErrorCode::FormatError,
                                                "Truncated VideoClip audio sample rate entry");
        }
        out.audio_sample_rates.push_back(sr.value());
    }

    auto lang_cnt_r = r.read_u32();
    if (!lang_cnt_r || lang_cnt_r.value() > 1024u) {
        return Result<VideoClipAsset>::fail(ErrorCode::FormatError,
                                            "Invalid VideoClip audio language count");
    }
    out.audio_languages.reserve(lang_cnt_r.value());
    for (uint32_t i = 0; i < lang_cnt_r.value(); ++i) {
        auto lang = r.read_aligned_string();
        if (!lang) {
            return Result<VideoClipAsset>::fail(ErrorCode::FormatError,
                                                "Truncated VideoClip audio language entry");
        }
        out.audio_languages.push_back(std::move(lang.value()));
    }

    // Unity 2020.1+ inserted m_VideoShaders (vector<PPtr<Shader>>) before m_ExternalResources.
    bool has_video_shaders =
        (version.major > 2020u) || (version.major == 2020u && version.minor >= 1u);
    if (!has_video_shaders && version.major == 0 && r.remaining() >= 12u) {
        const size_t saved = r.position();
        auto maybe_cnt = r.read_u32();
        auto maybe_slen = r.read_u32();
        bool looks_like_empty_shaders = false;
        if (maybe_cnt && maybe_cnt.value() == 0u && maybe_slen && maybe_slen.value() >= 1u &&
            maybe_slen.value() <= 1024u && r.remaining() >= maybe_slen.value()) {
            const auto preview = payload.subspan(r.position(), maybe_slen.value());
            looks_like_empty_shaders = true;
            for (uint8_t b : preview) {
                if (b < 0x20u || b > 0x7Eu) {
                    looks_like_empty_shaders = false;
                    break;
                }
            }
        }
        (void)r.seek(saved);
        has_video_shaders = looks_like_empty_shaders;
    }
    if (has_video_shaders) {
        auto sh_cnt_r = r.read_u32();
        if (!sh_cnt_r || sh_cnt_r.value() > 1024u) {
            return Result<VideoClipAsset>::fail(ErrorCode::FormatError,
                                                "Invalid VideoClip m_VideoShaders count");
        }
        if (auto sk = r.skip(static_cast<size_t>(sh_cnt_r.value()) * 12u); !sk) {
            return Result<VideoClipAsset>::fail(ErrorCode::FormatError,
                                                "Truncated VideoClip m_VideoShaders");
        }
    }

    auto src_r = r.read_aligned_string();
    auto off_r = r.read_u64();
    auto sz_r = r.read_u64();
    if (!src_r || !off_r || !sz_r) {
        return Result<VideoClipAsset>::fail(ErrorCode::FormatError,
                                            "Truncated VideoClip m_ExternalResources");
    }
    out.resource_source = std::move(src_r.value());
    out.resource_offset = off_r.value();
    out.resource_size = sz_r.value();

    if (r.remaining() >= 1u) {
        if (auto sa = read_bool(r); sa) out.has_split_alpha = sa.value();
    }
    if (r.remaining() >= 1u) {
        if (auto sr = read_bool(r); sr) out.srgb = sr.value();
    }
    return Result<VideoClipAsset>::ok(std::move(out));
}

Result<VideoPlayerAsset> decode_video_player(std::span<const uint8_t> payload,
                                             const UnityVersion& version, bool big_endian) {
    BinaryReader r(payload, big_endian ? ByteOrder::Big : ByteOrder::Little);
    VideoPlayerAsset out{};

    auto go_r = read_pptr(r);
    auto en_r = read_bool(r);
    if (!go_r || !en_r || !r.align(4u)) {
        return Result<VideoPlayerAsset>::fail(ErrorCode::FormatError,
                                              "Truncated VideoPlayer Behaviour header");
    }
    out.game_object = go_r.value();
    out.enabled = en_r.value();

    auto clip_r = read_pptr(r);
    auto cam_alpha_r = r.read_f32();
    auto cam_3d_r = r.read_i32();
    auto cam_r = read_pptr(r);
    auto rt_r = read_pptr(r);
    auto mr_r = read_pptr(r);
    auto prop_r = r.read_aligned_string();
    auto rmode_r = r.read_i32();
    auto ar_r = r.read_i32();
    auto ds_r = r.read_i32();
    if (!clip_r || !cam_alpha_r || !cam_3d_r || !cam_r || !rt_r || !mr_r || !prop_r || !rmode_r ||
        !ar_r || !ds_r) {
        return Result<VideoPlayerAsset>::fail(ErrorCode::FormatError,
                                              "Truncated VideoPlayer properties");
    }
    out.video_clip = clip_r.value();
    out.target_camera_alpha = cam_alpha_r.value();
    out.target_camera_3d_layout = cam_3d_r.value();
    out.target_camera = cam_r.value();
    out.target_texture = rt_r.value();
    out.target_material_renderer = mr_r.value();
    out.target_material_property = std::move(prop_r.value());
    out.render_mode = rmode_r.value();
    out.aspect_ratio = ar_r.value();
    out.data_source = ds_r.value();

    if ((version.major > 2022u) || (version.major == 2022u && version.minor >= 2u)) {
        auto tum_r = r.read_i32();
        if (!tum_r) {
            return Result<VideoPlayerAsset>::fail(ErrorCode::FormatError,
                                                  "Truncated VideoPlayer m_TimeUpdateMode");
        }
        out.time_update_mode = tum_r.value();
    }

    auto speed_r = r.read_f32();
    auto aom_r = r.read_i32();
    if (!speed_r || !aom_r) {
        return Result<VideoPlayerAsset>::fail(ErrorCode::FormatError,
                                              "Truncated VideoPlayer playback fields");
    }
    out.playback_speed = speed_r.value();
    out.audio_output_mode = aom_r.value();

    auto tas_cnt_r = r.read_u32();
    if (!tas_cnt_r || tas_cnt_r.value() > 1024u) {
        return Result<VideoPlayerAsset>::fail(ErrorCode::FormatError,
                                              "Invalid VideoPlayer m_TargetAudioSources count");
    }
    out.target_audio_sources.reserve(tas_cnt_r.value());
    for (uint32_t i = 0; i < tas_cnt_r.value(); ++i) {
        auto pp = read_pptr(r);
        if (!pp) {
            return Result<VideoPlayerAsset>::fail(ErrorCode::FormatError,
                                                  "Truncated VideoPlayer m_TargetAudioSources");
        }
        out.target_audio_sources.push_back(pp.value());
    }

    auto vol_cnt_r = r.read_u32();
    if (!vol_cnt_r || vol_cnt_r.value() > 1024u) {
        return Result<VideoPlayerAsset>::fail(ErrorCode::FormatError,
                                              "Invalid VideoPlayer m_DirectAudioVolumes count");
    }
    out.direct_audio_volumes.reserve(vol_cnt_r.value());
    for (uint32_t i = 0; i < vol_cnt_r.value(); ++i) {
        auto v = r.read_f32();
        if (!v) {
            return Result<VideoPlayerAsset>::fail(ErrorCode::FormatError,
                                                  "Truncated VideoPlayer m_DirectAudioVolumes");
        }
        out.direct_audio_volumes.push_back(v.value());
    }

    auto url_r = r.read_aligned_string();
    if (!url_r) {
        return Result<VideoPlayerAsset>::fail(ErrorCode::FormatError,
                                              "Truncated VideoPlayer m_Url");
    }
    out.url = std::move(url_r.value());

    auto eat_cnt_r = r.read_u32();
    if (!eat_cnt_r || eat_cnt_r.value() > 1024u) {
        return Result<VideoPlayerAsset>::fail(ErrorCode::FormatError,
                                              "Invalid VideoPlayer m_EnabledAudioTracks count");
    }
    out.enabled_audio_tracks.reserve(eat_cnt_r.value());
    for (uint32_t i = 0; i < eat_cnt_r.value(); ++i) {
        auto b = r.read_u8();
        if (!b) {
            return Result<VideoPlayerAsset>::fail(ErrorCode::FormatError,
                                                  "Truncated VideoPlayer m_EnabledAudioTracks");
        }
        out.enabled_audio_tracks.push_back(b.value());
    }
    if (!r.align(4u)) {
        return Result<VideoPlayerAsset>::fail(ErrorCode::FormatError,
                                              "Truncated VideoPlayer m_EnabledAudioTracks padding");
    }

    auto dam_cnt_r = r.read_u32();
    if (!dam_cnt_r || dam_cnt_r.value() > 1024u) {
        return Result<VideoPlayerAsset>::fail(ErrorCode::FormatError,
                                              "Invalid VideoPlayer m_DirectAudioMutes count");
    }
    out.direct_audio_mutes.reserve(dam_cnt_r.value());
    for (uint32_t i = 0; i < dam_cnt_r.value(); ++i) {
        auto b = r.read_u8();
        if (!b) {
            return Result<VideoPlayerAsset>::fail(ErrorCode::FormatError,
                                                  "Truncated VideoPlayer m_DirectAudioMutes");
        }
        out.direct_audio_mutes.push_back(b.value());
    }
    if (!r.align(4u)) {
        return Result<VideoPlayerAsset>::fail(ErrorCode::FormatError,
                                              "Truncated VideoPlayer m_DirectAudioMutes padding");
    }

    if (r.remaining() >= 4u) {
        if (auto c = read_u16(r); c) out.controlled_audio_track_count = c.value();
        (void)r.align(4u);
    }
    if (r.remaining() >= 1u) {
        if (auto b = read_bool(r); b) out.play_on_awake = b.value();
    }
    if (r.remaining() >= 1u) {
        if (auto b = read_bool(r); b) out.skip_on_drop = b.value();
    }
    if (r.remaining() >= 1u) {
        if (auto b = read_bool(r); b) out.looping = b.value();
    }
    if (r.remaining() >= 1u) {
        if (auto b = read_bool(r); b) out.wait_for_first_frame = b.value();
    }
    return Result<VideoPlayerAsset>::ok(std::move(out));
}

} // namespace proscenia
