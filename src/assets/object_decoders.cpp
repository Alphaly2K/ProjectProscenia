#include "unitas/assets/object_decoders.hpp"

#include "unitas/assets/binary_reader.hpp"

namespace unitas {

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

Result<Vec3> read_vec3(BinaryReader& r) {
    auto x = r.read_f32();
    auto y = r.read_f32();
    auto z = r.read_f32();
    if (!x || !y || !z) {
        return Result<Vec3>::fail(ErrorCode::FormatError, "Truncated Vec3");
    }
    return Result<Vec3>::ok(Vec3{x.value(), y.value(), z.value()});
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

bool version_at_least(const UnityVersion& v, uint32_t major, uint32_t minor = 0,
                      uint32_t patch = 0) noexcept {
    if (v.major != major) return v.major > major;
    if (v.minor != minor) return v.minor > minor;
    return v.patch >= patch;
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
    // m_IsAlphaChannelOptional flag before m_Width). Verified black-box on 6000.3.11f1 fixtures.
    if (!version_at_least(version, 6000, 0)) {
        auto forced_fb_r = r.read_i32();
        auto downscale_fb_r = read_bool(r);
        if (!forced_fb_r || !downscale_fb_r) {
            return Result<Texture2DMeta>::fail(ErrorCode::FormatError,
                                               "Truncated Texture2D fallback fields");
        }
        if (auto a = r.align(4); !a) {
            return Result<Texture2DMeta>::fail(a.error().code, a.error().message);
        }
    }
    if (version_at_least(version, 2020, 2)) {
        auto alpha_trans_r = read_bool(r);
        if (!alpha_trans_r) {
            return Result<Texture2DMeta>::fail(alpha_trans_r.error().code,
                                               alpha_trans_r.error().message);
        }
        if (auto a = r.align(4); !a) {
            return Result<Texture2DMeta>::fail(a.error().code, a.error().message);
        }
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
    auto is_pre_processed_r = read_bool(r);
    auto ignore_mipmap_limit_r = version_at_least(version, 2022, 2) ? read_bool(r) : Result<bool>::ok(false);
    if (auto a = r.align(4); !a) {
        return Result<Texture2DMeta>::fail(a.error().code, a.error().message);
    }
    if (!name_r || !width_r || !height_r || !complete_sz_r ||
        !fmt_r || !mip_count_r || !readable_r || !is_pre_processed_r || !ignore_mipmap_limit_r) {
        return Result<Texture2DMeta>::fail(ErrorCode::FormatError,
                                           "Truncated Texture2D metadata");
    }

    if (version_at_least(version, 2022, 2)) {
        if (auto s = r.read_aligned_string(); !s) { // m_MipmapLimitGroupName
            return Result<Texture2DMeta>::fail(s.error().code, s.error().message);
        }
    }

    // m_StreamingMipmaps (bool aligned 4), m_StreamingMipmapsPriority (i32),
    // m_ImageCount (i32), m_TextureDimension (i32), GLTextureSettings (24..28 bytes),
    // m_LightmapFormat (i32), m_ColorSpace (i32).
    if (auto s = r.skip(4); !s) { // streaming mipmaps bool + pad
        return Result<Texture2DMeta>::fail(s.error().code, s.error().message);
    }
    if (auto s = r.skip(4); !s) { // streaming priority
        return Result<Texture2DMeta>::fail(s.error().code, s.error().message);
    }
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

} // namespace unitas
