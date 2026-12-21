#include "test_harness.hpp"

#include "unitas/assets/asset_bundle.hpp"
#include "unitas/assets/asset_database.hpp"
#include "unitas/assets/binary_reader.hpp"
#include "unitas/assets/boot_manifests.hpp"
#include "unitas/assets/clr_metadata_probe.hpp"
#include "unitas/assets/fsb5.hpp"
#include "unitas/assets/fsb5_vorbis_ogg.hpp"
#include "unitas/assets/lz4_block.hpp"
#include "unitas/assets/object_decoders.hpp"
#include "unitas/assets/player_probe.hpp"
#include "unitas/assets/serialized_file.hpp"
#include "unitas/assets/shader_probe.hpp"
#include "unitas/assets/texture_decoder.hpp"
#include "unitas/assets/unity_version.hpp"

#include <cstring>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

void push_u8(std::vector<uint8_t>& buf, uint8_t v) { buf.push_back(v); }
void push_u16_le(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}
void push_u32_le(std::vector<uint8_t>& buf, uint32_t v) {
    for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}
void push_i32_le(std::vector<uint8_t>& buf, int32_t v) { push_u32_le(buf, static_cast<uint32_t>(v)); }
void push_u64_le(std::vector<uint8_t>& buf, uint64_t v) {
    for (int i = 0; i < 8; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}
void push_u32_be(std::vector<uint8_t>& buf, uint32_t v) {
    for (int i = 3; i >= 0; --i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}
void push_u64_be(std::vector<uint8_t>& buf, uint64_t v) {
    for (int i = 7; i >= 0; --i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}
void push_cstr(std::vector<uint8_t>& buf, const std::string& s) {
    for (char c : s) buf.push_back(static_cast<uint8_t>(c));
    buf.push_back(0);
}
void push_aligned_str(std::vector<uint8_t>& buf, const std::string& s) {
    push_u32_le(buf, static_cast<uint32_t>(s.size()));
    for (char c : s) buf.push_back(static_cast<uint8_t>(c));
    while ((buf.size() % 4) != 0) buf.push_back(0);
}
void push_f32_le(std::vector<uint8_t>& buf, float v) {
    uint32_t raw = 0;
    std::memcpy(&raw, &v, sizeof(raw));
    push_u32_le(buf, raw);
}
void push_zeros(std::vector<uint8_t>& buf, size_t n) {
    for (size_t i = 0; i < n; ++i) buf.push_back(0);
}

std::vector<uint8_t> make_synthetic_sf_v22(const std::string& unity_ver) {
    std::vector<uint8_t> meta;
    push_cstr(meta, unity_ver);
    push_i32_le(meta, 19); // StandaloneWindows64
    push_u8(meta, 0);      // type_tree_enabled = false

    push_u32_le(meta, 1);  // 1 type
    push_i32_le(meta, 1);  // class_id = GameObject (1)
    push_u8(meta, 0);      // is_stripped
    push_u16_le(meta, 0xFFFFu); // script_type_index = -1
    push_zeros(meta, 16);  // old type hash

    push_u32_le(meta, 1);  // 1 object
    while ((meta.size() % 4) != 0) push_u8(meta, 0);
    push_u64_le(meta, 101); // path_id
    push_u64_le(meta, 0);   // byte_start
    push_u32_le(meta, 16);  // byte_size
    push_i32_le(meta, 0);   // type_index

    push_u32_le(meta, 0);   // script types
    push_u32_le(meta, 1);   // 1 external ref
    push_cstr(meta, "shared");
    push_zeros(meta, 16);
    push_i32_le(meta, 0);
    push_cstr(meta, "sharedassets0.assets");

    const uint64_t data_offset = 48u + meta.size();
    const uint64_t payload_size = 16u;
    const uint64_t total_size = data_offset + payload_size;

    std::vector<uint8_t> file;
    push_u32_be(file, 0);  // legacy metadata size (v22 uses extended)
    push_u32_be(file, 0);  // legacy file size
    push_u32_be(file, 22); // format_version = 22
    push_u32_be(file, 0);  // legacy data offset
    push_u8(file, 0);      // big_endian = false
    push_zeros(file, 3);
    push_u32_be(file, static_cast<uint32_t>(meta.size()));
    push_u64_be(file, total_size);
    push_u64_be(file, data_offset);
    push_u64_be(file, 0);  // reserved (end of 48-byte v22 header)
    file.insert(file.end(), meta.begin(), meta.end());
    push_zeros(file, payload_size);
    return file;
}

std::vector<uint8_t> make_synthetic_unityfs(const std::string& engine_ver) {
    std::vector<uint8_t> buf;
    push_cstr(buf, "UnityFS");
    push_u32_be(buf, 8);
    push_cstr(buf, "5.x.x");
    push_cstr(buf, engine_ver);
    push_u64_be(buf, 4096);
    push_u32_be(buf, 64);
    push_u32_be(buf, 128);
    push_u32_be(buf, 0x82u); // LZ4 (2) | blocksInfoAtEnd (0x80)
    return buf;
}

void write_bytes(const fs::path& p, const std::vector<uint8_t>& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
}

std::vector<uint8_t> make_minimal_pe(uint16_t machine) {
    std::vector<uint8_t> pe(0x100, 0);
    pe[0] = 'M';
    pe[1] = 'Z';
    pe[0x3C] = 0x80; // PE offset
    pe[0x80] = 'P';
    pe[0x81] = 'E';
    pe[0x84] = static_cast<uint8_t>(machine & 0xFFu);
    pe[0x85] = static_cast<uint8_t>((machine >> 8) & 0xFFu);
    return pe;
}

} // namespace

void register_asset_tests() {
    unitas::test::register_test("assets.unity_version_parse", [] {
        auto v1 = unitas::UnityVersion::parse("2022.3.62f3");
        UNITAS_EXPECT(v1.has_value());
        UNITAS_EXPECT(v1.value().major == 2022u);
        UNITAS_EXPECT(v1.value().minor == 3u);
        UNITAS_EXPECT(v1.value().patch == 62u);
        UNITAS_EXPECT(v1.value().release_type == 'f');
        UNITAS_EXPECT(v1.value().build == 3u);
        UNITAS_EXPECT(v1.value().line_key() == "2022.3");

        auto v2 = unitas::UnityVersion::parse("6000.0.85f2");
        UNITAS_EXPECT(v2.has_value());
        UNITAS_EXPECT(v2.value().major == 6000u);
        UNITAS_EXPECT(v2.value().line_key() == "6000.0");

        UNITAS_EXPECT(!unitas::UnityVersion::parse("invalid").has_value());
        UNITAS_EXPECT(!unitas::UnityVersion::parse("").has_value());
    });

    unitas::test::register_test("assets.binary_reader_bounds", [] {
        std::vector<uint8_t> data{0x01, 0x02, 0x03, 0x04};
        unitas::BinaryReader r(data, unitas::ByteOrder::Little);
        auto v = r.read_u32();
        UNITAS_EXPECT(v.has_value() && v.value() == 0x04030201u);
        UNITAS_EXPECT(!r.read_u8().has_value());
    });

    unitas::test::register_test("assets.serialized_file_v22_synthetic", [] {
        auto raw = make_synthetic_sf_v22("2022.3.62f3");
        auto sf_r = unitas::SerializedFile::parse(raw);
        UNITAS_EXPECT(sf_r.has_value());
        if (!sf_r.has_value()) {
            return;
        }
        const auto& sf = sf_r.value();
        UNITAS_EXPECT(sf.header.format_version == 22u);
        UNITAS_EXPECT(sf.unity_version.line_key() == "2022.3");
        UNITAS_EXPECT(sf.target_platform == 19);
        UNITAS_EXPECT(sf.types.size() == 1u);
        UNITAS_EXPECT(sf.objects.size() == 1u);
        UNITAS_EXPECT(sf.objects[0].path_id == 101);
        UNITAS_EXPECT(sf.objects[0].class_id == 1);
        UNITAS_EXPECT(sf.externals.size() == 1u);
        UNITAS_EXPECT(sf.externals[0].path_name == "sharedassets0.assets");

        // Truncated buffer must fail cleanly.
        std::vector<uint8_t> truncated(raw.begin(), raw.begin() + 20);
        UNITAS_EXPECT(!unitas::SerializedFile::parse(truncated).has_value());
    });

    unitas::test::register_test("assets.unityfs_header_probe", [] {
        auto raw = make_synthetic_unityfs("6000.0.85f2");
        auto hdr_r = unitas::AssetBundleHeader::probe(raw);
        UNITAS_EXPECT(hdr_r.has_value());
        UNITAS_EXPECT(hdr_r.value().signature == "UnityFS");
        UNITAS_EXPECT(hdr_r.value().format_version == 8u);
        UNITAS_EXPECT(hdr_r.value().engine_version.line_key() == "6000.0");
        UNITAS_EXPECT(hdr_r.value().info_compression == unitas::BundleCompressionKind::Lz4);
        UNITAS_EXPECT(hdr_r.value().blocks_info_at_end);
    });

    unitas::test::register_test("assets.player_probe_variants", [] {
        const fs::path base = fs::temp_directory_path() / "unitas_probe_test";
        std::error_code ec;
        fs::remove_all(base, ec);

        // 1. Win64 Mono
        const fs::path mono64 = base / "mono64";
        write_bytes(mono64 / "UnityPlayer.dll", make_minimal_pe(0x8664u));
        write_bytes(mono64 / "Demo_Data" / "Managed" / "Assembly-CSharp.dll", {0x4D, 0x5A});
        write_bytes(mono64 / "Demo_Data" / "globalgamemanagers", make_synthetic_sf_v22("2022.3.62f3"));
        auto r1 = unitas::probe_player_directory(mono64.string());
        UNITAS_EXPECT(r1.has_value());
        UNITAS_EXPECT(r1.value().platform == unitas::DetectedPlatform::Windows);
        UNITAS_EXPECT(r1.value().pointer_bits == 64u);
        UNITAS_EXPECT(r1.value().scripting_backend == unitas::DetectedScriptingBackend::Mono);
        UNITAS_EXPECT(r1.value().support == unitas::PlayerSupportStatus::SupportedTarget);
        UNITAS_EXPECT(r1.value().unity_version.line_key() == "2022.3");

        // 2. Win64 IL2CPP
        const fs::path il2cpp64 = base / "il2cpp64";
        write_bytes(il2cpp64 / "UnityPlayer.dll", make_minimal_pe(0x8664u));
        write_bytes(il2cpp64 / "GameAssembly.dll", make_minimal_pe(0x8664u));
        write_bytes(il2cpp64 / "Demo_Data" / "il2cpp_data" / "Metadata" / "global-metadata.dat", {0});
        auto r2 = unitas::probe_player_directory(il2cpp64.string());
        UNITAS_EXPECT(r2.has_value());
        UNITAS_EXPECT(r2.value().scripting_backend == unitas::DetectedScriptingBackend::Il2Cpp);
        UNITAS_EXPECT(r2.value().support == unitas::PlayerSupportStatus::UnsupportedScriptingBackend);

        // 3. Win32 Mono
        const fs::path mono32 = base / "mono32";
        write_bytes(mono32 / "UnityPlayer.dll", make_minimal_pe(0x014Cu));
        write_bytes(mono32 / "Demo_Data" / "Managed" / "Assembly-CSharp.dll", {0x4D, 0x5A});
        auto r3 = unitas::probe_player_directory(mono32.string());
        UNITAS_EXPECT(r3.has_value());
        UNITAS_EXPECT(r3.value().pointer_bits == 32u);
        UNITAS_EXPECT(r3.value().support == unitas::PlayerSupportStatus::UnsupportedArchitecture);

        // 4. Android APK layout
        const fs::path droid = base / "android";
        fs::create_directories(droid / "assets" / "bin" / "Data");
        auto r4 = unitas::probe_player_directory(droid.string());
        UNITAS_EXPECT(r4.has_value());
        UNITAS_EXPECT(r4.value().platform == unitas::DetectedPlatform::Android);
        UNITAS_EXPECT(r4.value().support == unitas::PlayerSupportStatus::UnsupportedPlatform);

        fs::remove_all(base, ec);
    });

    unitas::test::register_test("assets.object_decoders_synthetic", [] {
        // MonoScript
        std::vector<uint8_t> ms_buf;
        push_aligned_str(ms_buf, "DialogueRunner");
        push_i32_le(ms_buf, 10);
        push_zeros(ms_buf, 16);
        push_aligned_str(ms_buf, "DialogueRunner");
        push_aligned_str(ms_buf, "Game.Story");
        push_aligned_str(ms_buf, "Assembly-CSharp");
        auto ms_r = unitas::decode_mono_script(ms_buf);
        UNITAS_EXPECT(ms_r.has_value());
        UNITAS_EXPECT(ms_r.value().assembly_name == "Assembly-CSharp");
        UNITAS_EXPECT(ms_r.value().namespace_name == "Game.Story");
        UNITAS_EXPECT(ms_r.value().execution_order == 10);

        // GameObject
        std::vector<uint8_t> go_buf;
        push_u32_le(go_buf, 1);
        push_i32_le(go_buf, 0);
        push_u64_le(go_buf, 42);
        push_u32_le(go_buf, 5); // layer = UI
        push_aligned_str(go_buf, "MainCanvas");
        push_u16_le(go_buf, 0);
        push_u8(go_buf, 1);
        auto go_r = unitas::decode_game_object(go_buf);
        UNITAS_EXPECT(go_r.has_value());
        UNITAS_EXPECT(go_r.value().name == "MainCanvas");
        UNITAS_EXPECT(go_r.value().layer == 5u);
        UNITAS_EXPECT(go_r.value().is_active);
        UNITAS_EXPECT(go_r.value().components.size() == 1u);
        UNITAS_EXPECT(go_r.value().components[0].path_id == 42);

        // Transform
        std::vector<uint8_t> tr_buf;
        push_i32_le(tr_buf, 0);
        push_u64_le(tr_buf, 7);
        push_f32_le(tr_buf, 0.0f);
        push_f32_le(tr_buf, 0.0f);
        push_f32_le(tr_buf, 0.0f);
        push_f32_le(tr_buf, 1.0f);
        push_f32_le(tr_buf, 1.0f);
        push_f32_le(tr_buf, 2.0f);
        push_f32_le(tr_buf, -3.0f);
        push_f32_le(tr_buf, 1.0f);
        push_f32_le(tr_buf, 1.0f);
        push_f32_le(tr_buf, 1.0f);
        push_u32_le(tr_buf, 0); // children
        push_i32_le(tr_buf, 0);
        push_u64_le(tr_buf, 0); // father
        auto tr_r = unitas::decode_transform(tr_buf);
        UNITAS_EXPECT(tr_r.has_value());
        UNITAS_EXPECT(tr_r.value().game_object.path_id == 7);
        UNITAS_EXPECT_NEAR(tr_r.value().local_position.y, 2.0f, 1e-5f);
        UNITAS_EXPECT_NEAR(tr_r.value().local_position.z, -3.0f, 1e-5f);

        // TextAsset
        std::vector<uint8_t> ta_buf;
        push_aligned_str(ta_buf, "intro.nani");
        push_aligned_str(ta_buf, "hello");
        auto ta_r = unitas::decode_text_asset(ta_buf);
        UNITAS_EXPECT(ta_r.has_value());
        UNITAS_EXPECT(ta_r.value().name == "intro.nani");
        UNITAS_EXPECT(ta_r.value().script.size() == 5u);

        // AudioClip
        std::vector<uint8_t> ac_buf;
        push_aligned_str(ac_buf, "bgm_title");
        push_i32_le(ac_buf, 2); // Streaming
        push_i32_le(ac_buf, 2); // Stereo
        push_i32_le(ac_buf, 48000);
        push_i32_le(ac_buf, 16);
        push_f32_le(ac_buf, 12.5f);
        push_u8(ac_buf, 0);
        push_zeros(ac_buf, 3);
        push_i32_le(ac_buf, 0);
        push_u8(ac_buf, 1);
        push_u8(ac_buf, 0);
        push_u8(ac_buf, 0);
        push_u8(ac_buf, 0);
        push_aligned_str(ac_buf, "resources.resource");
        push_u64_le(ac_buf, 0);
        push_u64_le(ac_buf, 4096);
        push_i32_le(ac_buf, 1); // Vorbis
        auto ac_r = unitas::decode_audio_clip_meta(ac_buf);
        UNITAS_EXPECT(ac_r.has_value());
        UNITAS_EXPECT(ac_r.value().name == "bgm_title");
        UNITAS_EXPECT(ac_r.value().frequency == 48000);
        UNITAS_EXPECT(ac_r.value().compression_format == 1);
        UNITAS_EXPECT(ac_r.value().resource_source == "resources.resource");

        // Texture2D (Unity 6000.x layout)
        std::vector<uint8_t> tex_buf;
        push_aligned_str(tex_buf, "Atlas");
        push_u32_le(tex_buf, 0);          // m_IsAlphaChannelOptional (aligned)
        push_i32_le(tex_buf, 1024);       // width
        push_i32_le(tex_buf, 512);        // height
        push_u32_le(tex_buf, 524288u);    // completeImageSize
        push_i32_le(tex_buf, 0);          // m_MipsStripped
        push_i32_le(tex_buf, 25);         // BC7
        push_i32_le(tex_buf, 1);          // mipCount
        push_u32_le(tex_buf, 0);          // readable + preprocessed + ignoreMipmapLimit + pad
        push_aligned_str(tex_buf, "");    // m_MipmapLimitGroupName
        push_u32_le(tex_buf, 0);          // streamingMipmaps
        push_i32_le(tex_buf, 0);          // streamingPriority
        push_i32_le(tex_buf, 1);          // imageCount
        push_i32_le(tex_buf, 2);          // textureDimension
        push_zeros(tex_buf, 24);          // GLTextureSettings
        push_i32_le(tex_buf, 0);          // lightmapFormat
        push_i32_le(tex_buf, 1);          // colorSpace
        push_u32_le(tex_buf, 0);          // platformBlob len
        push_u32_le(tex_buf, 0);          // inline image data len
        push_u64_le(tex_buf, 4096u);      // stream offset
        push_u32_le(tex_buf, 524288u);    // stream size
        push_aligned_str(tex_buf, "resources.assets.resS");
        auto v6 = unitas::UnityVersion::parse("6000.3.11f1");
        UNITAS_EXPECT(v6.has_value());
        auto tex_r = unitas::decode_texture2d_meta(tex_buf, v6.value());
        UNITAS_EXPECT(tex_r.has_value());
        if (tex_r.has_value()) {
            UNITAS_EXPECT(tex_r.value().name == "Atlas");
            UNITAS_EXPECT(tex_r.value().width == 1024 && tex_r.value().height == 512);
            UNITAS_EXPECT(tex_r.value().texture_format == 25);
            UNITAS_EXPECT(tex_r.value().stream_data.path == "resources.assets.resS");
            UNITAS_EXPECT(tex_r.value().stream_data.offset == 4096u);
        }

        // read_file_prefix must succeed on files larger than prefix_bytes.
        const fs::path big_path = fs::temp_directory_path() / "unitas_prefix_test.bin";
        std::vector<uint8_t> big(8192, 0xAB);
        big[0] = 'M';
        big[1] = 'Z';
        write_bytes(big_path, big);
        auto pref_r = unitas::read_file_prefix(big_path.string(), 64u);
        UNITAS_EXPECT(pref_r.has_value());
        UNITAS_EXPECT(pref_r.value().size() == 64u);
        UNITAS_EXPECT(pref_r.value()[0] == 'M' && pref_r.value()[1] == 'Z');
        std::error_code ec2;
        fs::remove(big_path, ec2);
    });

    unitas::test::register_test("assets.texture_decoder_bc1_bc3", [] {
        // Alpha8 (2x2)
        std::vector<uint8_t> a8{0, 64, 128, 255};
        auto r_a8 = unitas::decode_texture_to_rgba8(a8, 2, 2, 1);
        UNITAS_EXPECT(r_a8.has_value());
        UNITAS_EXPECT(r_a8.value().pixels[3] == 0 && r_a8.value().pixels[15] == 255);

        // RGB24 (1x1)
        std::vector<uint8_t> rgb{10, 20, 30};
        auto r_rgb = unitas::decode_texture_to_rgba8(rgb, 1, 1, 3);
        UNITAS_EXPECT(r_rgb.has_value());
        UNITAS_EXPECT(r_rgb.value().pixels[0] == 10 && r_rgb.value().pixels[1] == 20 &&
                      r_rgb.value().pixels[2] == 30 && r_rgb.value().pixels[3] == 255);

        // DXT1 4x4 block: c0=0xF800 (pure red, > c1=0x001F pure blue), all indices=0
        std::vector<uint8_t> bc1{0x00, 0xF8, 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00};
        auto r_bc1 = unitas::decode_texture_to_rgba8(bc1, 4, 4, 10);
        UNITAS_EXPECT(r_bc1.has_value());
        UNITAS_EXPECT(r_bc1.value().pixels[0] == 255 && r_bc1.value().pixels[1] == 0 &&
                      r_bc1.value().pixels[2] == 0 && r_bc1.value().pixels[3] == 255);

        // DXT1 transparent mode (c0 <= c1): index 3 -> transparent black (0,0,0,0)
        std::vector<uint8_t> bc1_t{0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        auto r_bc1t = unitas::decode_texture_to_rgba8(bc1_t, 4, 4, 10);
        UNITAS_EXPECT(r_bc1t.has_value());
        UNITAS_EXPECT(r_bc1t.value().pixels[3] == 0);

        // DXT5 4x4 block: alpha a0=200, a1=100, all indices=0 -> alpha=200; color pure red
        std::vector<uint8_t> bc3{200, 100, 0, 0, 0, 0, 0, 0,
                                 0x00, 0xF8, 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00};
        auto r_bc3 = unitas::decode_texture_to_rgba8(bc3, 4, 4, 12);
        UNITAS_EXPECT(r_bc3.has_value());
        UNITAS_EXPECT(r_bc3.value().pixels[0] == 255 && r_bc3.value().pixels[3] == 200);
        UNITAS_EXPECT(!unitas::decode_texture_to_rgba8(bc3, 4, 4, 999).has_value());
    });

    unitas::test::register_test("assets.database_texture_flips_unity_bottom_up", [] {
        // Synthetic 2x2 RGBA32 payload in Unity bottom-to-top order:
        // row 0 (bottom) = green, row 1 (top) = red.
        std::vector<uint8_t> payload{
            0, 255, 0, 255,   0, 255, 0, 255,
            255, 0, 0, 255,   255, 0, 0, 255,
        };
        unitas::LoadedSerializedFile owner{};
        unitas::Texture2DMeta meta{};
        meta.name = "flip_check";
        meta.width = 2;
        meta.height = 2;
        meta.texture_format = 4; // RGBA32
        meta.image_data_offset = 0;
        meta.image_data_size = static_cast<uint32_t>(payload.size());

        unitas::AssetDatabase db(".");
        auto dec_r = db.decode_texture_rgba8(owner, meta, payload);
        UNITAS_EXPECT(dec_r.has_value());
        if (!dec_r) return;
        const auto& px = dec_r.value().pixels;
        // Top row (y=0) must now be red; bottom row (y=1) must be green.
        UNITAS_EXPECT(px[0] == 255 && px[1] == 0 && px[2] == 0 && px[3] == 255);
        UNITAS_EXPECT(px[8] == 0 && px[9] == 255 && px[10] == 0 && px[11] == 255);
    });

    unitas::test::register_test("assets.fsb5_parse_synthetic", [] {
        // Minimal FSB5 v1 bank with 1 stereo 48kHz Vorbis sample + 1 extra VORBISDATA chunk + name.
        std::vector<uint8_t> fsb;
        fsb.insert(fsb.end(), {'F', 'S', 'B', '5'});
        push_u32_le(fsb, 1u);   // version
        push_u32_le(fsb, 1u);   // numSamples
        // sample header: 8 bytes base + 4 bytes chunk hdr + 4 bytes crc32 = 16 bytes
        push_u32_le(fsb, 16u);  // sampleHeadersSize
        const std::string sname = "voice_01";
        const uint32_t name_tbl_sz = static_cast<uint32_t>(4u + sname.size() + 1u);
        push_u32_le(fsb, name_tbl_sz);
        push_u32_le(fsb, 256u); // dataSize
        push_u32_le(fsb, 15u);  // mode = Vorbis
        push_zeros(fsb, 32u);   // zero/flags + hash + dummy -> total header = 60 bytes
        UNITAS_EXPECT(fsb.size() == 60u);

        // base sample u64: has_next=1 | freq_code=9 (48kHz) | ch_bit=1 (stereo) | off=0 | samples=1024
        const uint64_t meta = 1ULL | (9ULL << 1u) | (1ULL << 5u) | (0ULL << 6u) | (1024ULL << 34u);
        push_u64_le(fsb, meta);
        // extra chunk: has_next=0 | len=4 | type=11 (VORBISDATA)
        const uint32_t ch_hdr = (4u << 1u) | (11u << 25u);
        push_u32_le(fsb, ch_hdr);
        push_u32_le(fsb, 0x12345678u);
        // name table
        push_u32_le(fsb, 4u);
        push_cstr(fsb, sname);
        // data section
        push_zeros(fsb, 256u);

        auto bank_r = unitas::Fsb5Bank::parse(fsb);
        UNITAS_EXPECT(bank_r.has_value());
        if (bank_r.has_value()) {
            const auto& b = bank_r.value();
            UNITAS_EXPECT(b.version == 1u);
            UNITAS_EXPECT(b.mode == unitas::Fsb5Mode::Vorbis);
            UNITAS_EXPECT(b.samples.size() == 1u);
            UNITAS_EXPECT(b.samples[0].name == "voice_01");
            UNITAS_EXPECT(b.samples[0].frequency == 48000u);
            UNITAS_EXPECT(b.samples[0].channels == 2u);
            UNITAS_EXPECT(b.samples[0].samples == 1024u);
            UNITAS_EXPECT(b.samples[0].data_size == 256u);
            UNITAS_EXPECT(b.samples[0].has_vorbis_meta &&
                          b.samples[0].vorbis_crc32 == 0x12345678u);
        }
    });

    unitas::test::register_test("assets.fsb5_vorbis_ogg_rebuild_synthetic", [] {
        unitas::Fsb5Sample sample{};
        sample.channels = 2u;
        sample.frequency = 48000u;
        sample.samples = 1024u;
        std::vector<uint8_t> setup{0x05, 'v', 'o', 'r', 'b', 'i', 's', 0x00, 0x01};
        std::vector<uint8_t> payload{0x04, 0x00, 0xAA, 0xBB, 0xCC, 0xDD, 0x00, 0x00};

        auto ogg_r = unitas::rebuild_fsb5_vorbis_to_ogg(sample, payload, setup);
        UNITAS_EXPECT(ogg_r.has_value());
        if (ogg_r) {
            const auto& o = ogg_r.value();
            UNITAS_EXPECT(o.size() > 64u);
            UNITAS_EXPECT(o[0] == 'O' && o[1] == 'g' && o[2] == 'g' && o[3] == 'S');
            UNITAS_EXPECT(o[5] == 0x02u); // BOS flag on page 0
        }
        // Invalid setup packet must fail cleanly.
        std::vector<uint8_t> bad_setup{0x01, 'b', 'a', 'd'};
        UNITAS_EXPECT(!unitas::rebuild_fsb5_vorbis_to_ogg(sample, payload, bad_setup).has_value());
    });

    unitas::test::register_test("assets.ugui_and_manager_decoders_synthetic", [] {
        // CanvasGroup
        std::vector<uint8_t> cg_buf;
        push_i32_le(cg_buf, 0);
        push_u64_le(cg_buf, 9);
        push_u8(cg_buf, 1);
        push_zeros(cg_buf, 3);
        push_f32_le(cg_buf, 0.5f);
        push_u8(cg_buf, 1);
        push_u8(cg_buf, 0);
        push_u8(cg_buf, 1);
        push_u8(cg_buf, 0);
        auto cg_r = unitas::decode_canvas_group(cg_buf);
        UNITAS_EXPECT(cg_r.has_value());
        if (cg_r.has_value()) {
            UNITAS_EXPECT_NEAR(cg_r.value().alpha, 0.5f, 1e-5f);
            UNITAS_EXPECT(cg_r.value().interactable && !cg_r.value().blocks_raycasts &&
                          cg_r.value().ignore_parent_groups);
        }

        // MonoBehaviour header
        std::vector<uint8_t> mb_buf;
        push_i32_le(mb_buf, 0);
        push_u64_le(mb_buf, 12);
        push_u32_le(mb_buf, 1);
        push_i32_le(mb_buf, 1);
        push_u64_le(mb_buf, 300);
        push_aligned_str(mb_buf, "");
        push_u32_le(mb_buf, 0xDEADBEEFu); // custom payload
        auto mb_r = unitas::decode_mono_behaviour_header(mb_buf);
        UNITAS_EXPECT(mb_r.has_value());
        if (mb_r.has_value()) {
            UNITAS_EXPECT(mb_r.value().game_object.path_id == 12);
            UNITAS_EXPECT(mb_r.value().script.file_id == 1 && mb_r.value().script.path_id == 300);
            UNITAS_EXPECT(mb_r.value().custom_data_offset == mb_buf.size() - 4u);
        }

        // ResourceManager
        std::vector<uint8_t> rm_buf;
        push_u32_le(rm_buf, 1);
        push_aligned_str(rm_buf, "ui/title");
        push_i32_le(rm_buf, 4);
        push_u64_le(rm_buf, 77);
        auto rm_r = unitas::decode_resource_manager(rm_buf);
        UNITAS_EXPECT(rm_r.has_value());
        if (rm_r.has_value()) {
            UNITAS_EXPECT(rm_r.value().entries.size() == 1u);
            UNITAS_EXPECT(rm_r.value().entries[0].first == "ui/title");
            UNITAS_EXPECT(rm_r.value().entries[0].second.path_id == 77);
        }
    });

    unitas::test::register_test("assets.sprite_renderer_decode_versioned", [] {
        auto make_sr = [&](size_t u8_flags) {
            std::vector<uint8_t> buf;
            push_i32_le(buf, 0);
            push_u64_le(buf, 55); // m_GameObject
            buf.push_back(1u);    // m_Enabled
            push_zeros(buf, u8_flags);
            while ((buf.size() % 4u) != 0u) buf.push_back(0u);
            push_zeros(buf, 36u); // lightmap indices + 2 Vec4
            push_u32_le(buf, 1u); // 1 material
            push_zeros(buf, 12u); // material PPtr
            push_zeros(buf, 40u); // static batch + probe anchor + light probe override
            push_i32_le(buf, 7);  // m_SortingLayerID
            buf.push_back(0u);
            buf.push_back(0u);    // m_SortingLayer
            buf.push_back(0x05u);
            buf.push_back(0x00u); // m_SortingOrder = 5
            push_i32_le(buf, 2);
            push_u64_le(buf, 99); // m_Sprite
            push_f32_le(buf, 1.0f);
            push_f32_le(buf, 0.5f);
            push_f32_le(buf, 0.25f);
            push_f32_le(buf, 0.75f); // m_Color
            buf.push_back(1u);       // m_FlipX
            buf.push_back(0u);       // m_FlipY
            return buf;
        };

        auto v2022 = unitas::UnityVersion::parse("2022.3.10f1").value();
        auto r22 = unitas::decode_sprite_renderer(make_sr(9u), v2022, false);
        UNITAS_EXPECT(r22.has_value());
        if (r22.has_value()) {
            UNITAS_EXPECT(r22.value().game_object.path_id == 55);
            UNITAS_EXPECT(r22.value().enabled);
            UNITAS_EXPECT(r22.value().sorting_layer_id == 7);
            UNITAS_EXPECT(r22.value().sorting_order == 5);
            UNITAS_EXPECT(r22.value().sprite.file_id == 2 && r22.value().sprite.path_id == 99);
            UNITAS_EXPECT_NEAR(r22.value().color.g, 0.5f, 1e-5f);
            UNITAS_EXPECT(r22.value().flip_x && !r22.value().flip_y);
        }

        auto v6000 = unitas::UnityVersion::parse("6000.3.11f1").value();
        auto r6 = unitas::decode_sprite_renderer(make_sr(12u), v6000, false);
        UNITAS_EXPECT(r6.has_value());
        if (r6.has_value()) {
            UNITAS_EXPECT(r6.value().sorting_order == 5);
            UNITAS_EXPECT(r6.value().sprite.path_id == 99);
            UNITAS_EXPECT(r6.value().flip_x);
        }
    });

    unitas::test::register_test("assets.lz4_block_decompress", [] {
        // Literal "abcd" (4) + match offset=4, len=8 (token=0x44 -> lit=4, match=4+4=8) -> "abcdabcdabcd"
        std::vector<uint8_t> comp{0x44, 'a', 'b', 'c', 'd', 0x04, 0x00};
        auto out_r = unitas::decompress_lz4_block(comp, 12u);
        UNITAS_EXPECT(out_r.has_value());
        if (out_r.has_value()) {
            std::string s(out_r.value().begin(), out_r.value().end());
            UNITAS_EXPECT(s == "abcdabcdabcd");
        }
        // Invalid offset=0 must fail cleanly.
        std::vector<uint8_t> bad{0x40, 'a', 'b', 'c', 'd', 0x00, 0x00};
        UNITAS_EXPECT(!unitas::decompress_lz4_block(bad, 8u).has_value());
    });

    unitas::test::register_test("assets.unityfs_directory_extract", [] {
        // Build uncompressed blocksInfo + 1 LZ4-compressed node ("hello_bundle").
        const std::string payload = "hello_bundle";
        std::vector<uint8_t> info;
        push_zeros(info, 16u); // uncompressedDataHash
        push_u32_be(info, 1u); // 1 block
        push_u32_be(info, static_cast<uint32_t>(payload.size()));
        push_u32_be(info, static_cast<uint32_t>(payload.size()));
        info.push_back(0u);
        info.push_back(0u); // block flags = uncompressed
        push_u32_be(info, 1u); // 1 node
        push_u64_be(info, 0u); // offset
        push_u64_be(info, payload.size());
        push_u32_be(info, 4u); // flags
        push_cstr(info, "CAB-demo");

        std::vector<uint8_t> hdr;
        push_cstr(hdr, "UnityFS");
        push_u32_be(hdr, 8u);
        push_cstr(hdr, "5.x.x");
        push_cstr(hdr, "6000.3.11f1");
        const size_t total_size_pos = hdr.size();
        push_u64_be(hdr, 0u); // patched below
        push_u32_be(hdr, static_cast<uint32_t>(info.size()));
        push_u32_be(hdr, static_cast<uint32_t>(info.size()));
        push_u32_be(hdr, 0x00u); // uncompressed inline blocksInfo
        while ((hdr.size() % 16u) != 0u) hdr.push_back(0u);

        std::vector<uint8_t> bundle = hdr;
        bundle.insert(bundle.end(), info.begin(), info.end());
        bundle.insert(bundle.end(), payload.begin(), payload.end());
        const uint64_t total = bundle.size();
        for (int i = 0; i < 8; ++i) {
            bundle[total_size_pos + static_cast<size_t>(i)] =
                static_cast<uint8_t>((total >> ((7 - i) * 8)) & 0xFFu);
        }

        auto dir_r = unitas::AssetBundleDirectory::parse(bundle);
        UNITAS_EXPECT(dir_r.has_value());
        if (dir_r.has_value()) {
            UNITAS_EXPECT(dir_r.value().nodes.size() == 1u);
            auto node_r = dir_r.value().extract_node(bundle, "CAB-demo");
            UNITAS_EXPECT(node_r.has_value());
            if (node_r.has_value()) {
                std::string got(node_r.value().begin(), node_r.value().end());
                UNITAS_EXPECT(got == payload);
            }
        }
    });

    unitas::test::register_test("assets.boot_manifests_parse", [] {
        const std::string sa_json = R"({"names":["Assembly-CSharp.dll","DOTween.dll"],"types":[16,16]})";
        auto sa_r = unitas::parse_scripting_assemblies(sa_json);
        UNITAS_EXPECT(sa_r.has_value());
        if (sa_r) {
            UNITAS_EXPECT(sa_r.value().names.size() == 2u);
            UNITAS_EXPECT(sa_r.value().names[1] == "DOTween.dll");
            UNITAS_EXPECT(sa_r.value().types.size() == 2u && sa_r.value().types[0] == 16);
        }

        const std::string ri_json =
            R"({"root":[{"assemblyName":"Elringus.Naninovel.Runtime","nameSpace":"Naninovel","className":"RuntimeInitializer","methodName":"OnApplicationLoaded","loadTypes":0,"isUnityClass":false}]})";
        auto ri_r = unitas::parse_runtime_initialize_on_loads(ri_json);
        UNITAS_EXPECT(ri_r.has_value());
        if (ri_r) {
            UNITAS_EXPECT(ri_r.value().size() == 1u);
            UNITAS_EXPECT(ri_r.value()[0].class_name == "RuntimeInitializer");
            UNITAS_EXPECT(ri_r.value()[0].method_name == "OnApplicationLoaded");
            UNITAS_EXPECT(ri_r.value()[0].load_type == 0);
            UNITAS_EXPECT(!ri_r.value()[0].is_unity_class);
        }
    });

    unitas::test::register_test("assets.shader_dxbc_scan_synthetic", [] {
        // Minimal DXBC container with 1 SHEX chunk encoding PS 5.0 (type=0, maj=5, min=0).
        std::vector<uint8_t> buf;
        push_zeros(buf, 8u); // prefix noise
        buf.insert(buf.end(), {'D', 'X', 'B', 'C'});
        push_zeros(buf, 16u);  // checksum
        push_u32_le(buf, 1u);  // version
        const uint32_t total_sz = 36u + 12u;
        push_u32_le(buf, total_sz);
        push_u32_le(buf, 1u);  // chunkCount
        push_u32_le(buf, 36u); // chunk[0] offset
        // SHEX chunk header + version token
        buf.insert(buf.end(), {'S', 'H', 'E', 'X'});
        push_u32_le(buf, 4u);
        push_u32_le(buf, (0u << 16u) | (5u << 4u) | 0u); // PS 5.0
        push_zeros(buf, 4u); // trailing bytes

        const auto scan = unitas::scan_dxbc_containers(buf);
        UNITAS_EXPECT(scan.blobs.size() == 1u);
        if (scan.blobs.size() == 1u) {
            UNITAS_EXPECT(scan.blobs[0].offset_in_payload == 8u);
            UNITAS_EXPECT(scan.blobs[0].has_shex);
            UNITAS_EXPECT(scan.blobs[0].stage == unitas::DxbcStage::Pixel);
            UNITAS_EXPECT(scan.blobs[0].major_version == 5u && scan.blobs[0].minor_version == 0u);
        }
    });

    unitas::test::register_test("assets.shader_blob_table_lz4_extract", [] {
        // Build a minimal valid DXBC container (52 bytes) encoding VS 4.0 (type=1, maj=4, min=0).
        std::vector<uint8_t> dxbc;
        dxbc.insert(dxbc.end(), {'D', 'X', 'B', 'C'});
        push_zeros(dxbc, 16u);
        push_u32_le(dxbc, 1u);   // version
        push_u32_le(dxbc, 52u);  // total size
        push_u32_le(dxbc, 1u);   // chunkCount
        push_u32_le(dxbc, 36u);  // chunk[0] offset
        dxbc.insert(dxbc.end(), {'S', 'H', 'E', 'X'});
        push_u32_le(dxbc, 8u);
        push_u32_le(dxbc, (1u << 16u) | (4u << 4u) | 0u); // VS 4.0
        push_u32_le(dxbc, 2u); // SM4 program length in DWORDs (header + len)

        // LZ4 literal-only block for 52 bytes: token=0xF0, extra_len=52-15=37, then raw bytes.
        std::vector<uint8_t> lz4;
        lz4.push_back(0xF0u);
        lz4.push_back(static_cast<uint8_t>(dxbc.size() - 15u));
        lz4.insert(lz4.end(), dxbc.begin(), dxbc.end());

        // Synthetic SerializedShader payload with prefix + trailing blob table.
        std::vector<uint8_t> payload;
        push_zeros(payload, 16u); // shader header prefix
        push_u32_le(payload, 1u); // platforms.size = 1
        push_u32_le(payload, 4u); // platform = D3D11 (4)
        // offsets[1][1] = {0}
        push_u32_le(payload, 1u);
        push_u32_le(payload, 1u);
        push_u32_le(payload, 0u);
        // compressedLengths[1][1] = {lz4.size()}
        push_u32_le(payload, 1u);
        push_u32_le(payload, 1u);
        push_u32_le(payload, static_cast<uint32_t>(lz4.size()));
        // decompressedLengths[1][1] = {dxbc.size()}
        push_u32_le(payload, 1u);
        push_u32_le(payload, 1u);
        push_u32_le(payload, static_cast<uint32_t>(dxbc.size()));
        // compressedBlob[]
        push_u32_le(payload, static_cast<uint32_t>(lz4.size()));
        payload.insert(payload.end(), lz4.begin(), lz4.end());

        auto tbl_r = unitas::find_shader_blob_table(payload);
        UNITAS_EXPECT(tbl_r.has_value());
        if (tbl_r) {
            UNITAS_EXPECT(tbl_r.value().programs.size() == 1u);
            UNITAS_EXPECT(tbl_r.value().programs[0].platform == 4u);
            UNITAS_EXPECT(tbl_r.value().programs[0].decompressed_length == 52u);
        }

        auto ext_r = unitas::extract_shader_dxbc(payload, 4u);
        UNITAS_EXPECT(ext_r.has_value());
        if (ext_r && ext_r.value().blobs.size() == 1u) {
            UNITAS_EXPECT(ext_r.value().blobs[0].stage == unitas::DxbcStage::Vertex);
            UNITAS_EXPECT(ext_r.value().blobs[0].major_version == 4u);
        }
        UNITAS_EXPECT(!unitas::extract_shader_dxbc(payload, 99u).has_value());

        // Synthesizing RDEF on a stripped DXBC must add a valid RDEF chunk detected by scan.
        auto patched = unitas::synthesize_dxbc_rdef(dxbc);
        auto pscan = unitas::scan_dxbc_containers(patched);
        UNITAS_EXPECT(pscan.blobs.size() == 1u);
        if (pscan.blobs.size() == 1u) {
            UNITAS_EXPECT(pscan.blobs[0].has_rdef);
            UNITAS_EXPECT(pscan.blobs[0].chunk_count == 2u);
        }
        // Calling again must be a no-op.
        UNITAS_EXPECT(unitas::synthesize_dxbc_rdef(patched).size() == patched.size());
    });

    unitas::test::register_test("assets.decode_material_tex_envs", [] {
        auto push_f32_le = [](std::vector<uint8_t>& buf, float v) {
            uint32_t u = 0;
            std::memcpy(&u, &v, sizeof(u));
            push_u32_le(buf, u);
        };
        auto build_mat = [&](bool split_kw) {
            std::vector<uint8_t> buf;
            push_aligned_str(buf, "TestMat");
            push_i32_le(buf, 0);          // m_Shader.fileID
            push_u64_le(buf, 77u);        // m_Shader.pathID
            if (split_kw) {
                push_u32_le(buf, 1u);
                push_aligned_str(buf, "UNITY_UI_CLIP_RECT");
                push_u32_le(buf, 0u);
            } else {
                push_aligned_str(buf, "LEGACY_KW");
            }
            push_u32_le(buf, 4u);         // m_LightmapFlags
            push_u8(buf, 0u);             // m_EnableInstancingVariants
            push_u8(buf, 0u);             // m_DoubleSidedGI
            push_u8(buf, 0u);             // align pad
            push_u8(buf, 0u);
            push_i32_le(buf, -1);         // m_CustomRenderQueue
            push_u32_le(buf, 0u);         // stringTagMap
            push_u32_le(buf, 0u);         // disabledShaderPasses
            push_u32_le(buf, 1u);         // m_TexEnvs count
            push_aligned_str(buf, "_MainTex");
            push_i32_le(buf, 0);          // fileID
            push_u64_le(buf, 232u);       // pathID
            push_f32_le(buf, 2.0f);       // scale.x
            push_f32_le(buf, 3.0f);       // scale.y
            push_f32_le(buf, 0.25f);      // offset.x
            push_f32_le(buf, 0.5f);       // offset.y
            return buf;
        };
        auto v6 = unitas::UnityVersion::parse("6000.3.11f1");
        auto v2020 = unitas::UnityVersion::parse("2020.3.48f1");
        UNITAS_EXPECT(v6.has_value() && v2020.has_value());
        auto m6 = unitas::decode_material(build_mat(true), v6.value());
        UNITAS_EXPECT(m6.has_value());
        if (m6) {
            UNITAS_EXPECT(m6.value().name == "TestMat");
            UNITAS_EXPECT(m6.value().shader.path_id == 77);
            UNITAS_EXPECT(m6.value().tex_envs.size() == 1u);
            if (m6.value().tex_envs.size() == 1u) {
                const auto& te = m6.value().tex_envs[0];
                UNITAS_EXPECT(te.name == "_MainTex");
                UNITAS_EXPECT(te.texture.path_id == 232);
                UNITAS_EXPECT(te.scale.x == 2.0f && te.scale.y == 3.0f);
                UNITAS_EXPECT(te.offset.x == 0.25f && te.offset.y == 0.5f);
            }
        }
        auto m20 = unitas::decode_material(build_mat(false), v2020.value());
        UNITAS_EXPECT(m20.has_value());
        if (m20) {
            UNITAS_EXPECT(m20.value().tex_envs.size() == 1u);
            if (m20.value().tex_envs.size() == 1u) {
                UNITAS_EXPECT(m20.value().tex_envs[0].texture.path_id == 232);
            }
        }
    });

    unitas::test::register_test("assets.decode_font", [] {
        std::vector<uint8_t> buf;
        push_aligned_str(buf, "TestFont");
        push_f32_le(buf, 19.5f); // m_LineSpacing
        push_i32_le(buf, 0);     // m_DefaultMaterial
        push_u64_le(buf, 10u);
        push_f32_le(buf, 16.0f); // m_FontSize
        push_i32_le(buf, 0);     // m_Texture
        push_u64_le(buf, 11u);
        push_i32_le(buf, 0);     // m_AsciiStartOffset
        push_f32_le(buf, 1.0f);  // m_Tracking
        push_i32_le(buf, 0);     // m_CharacterSpacing
        push_i32_le(buf, 1);     // m_CharacterPadding
        push_i32_le(buf, -2);    // m_ConvertCase
        push_u32_le(buf, 0u);    // m_CharacterRects
        push_u32_le(buf, 1u);    // m_KerningValues (8B entry)
        push_u32_le(buf, 0x00410020u);
        push_f32_le(buf, -1.0f);
        push_f32_le(buf, 0.1f);  // m_PixelScale
        const std::vector<uint8_t> fake_ttf{0x00, 0x01, 0x00, 0x00, 0xAA, 0xBB};
        push_u32_le(buf, static_cast<uint32_t>(fake_ttf.size()));
        buf.insert(buf.end(), fake_ttf.begin(), fake_ttf.end());
        while ((buf.size() % 4u) != 0u) buf.push_back(0u);
        push_f32_le(buf, 15.0f); // m_Ascent
        push_f32_le(buf, -4.0f); // m_Descent
        push_u32_le(buf, 0u);    // m_DefaultStyle
        push_u32_le(buf, 1u);    // m_FontNames
        push_aligned_str(buf, "Test Family");

        auto fr = unitas::decode_font(buf);
        UNITAS_EXPECT(fr.has_value());
        if (fr) {
            UNITAS_EXPECT(fr.value().name == "TestFont");
            UNITAS_EXPECT_NEAR(fr.value().font_size, 16.0f, 1e-5f);
            UNITAS_EXPECT_NEAR(fr.value().line_spacing, 19.5f, 1e-5f);
            UNITAS_EXPECT(fr.value().font_data == fake_ttf);
            UNITAS_EXPECT(fr.value().font_names.size() == 1u &&
                          fr.value().font_names[0] == "Test Family");
        }
    });
}
