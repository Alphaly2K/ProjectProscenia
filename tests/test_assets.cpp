#include "test_harness.hpp"

#include "proscenia/assets/asset_bundle.hpp"
#include "proscenia/assets/asset_database.hpp"
#include "proscenia/assets/binary_reader.hpp"
#include "proscenia/assets/boot_manifests.hpp"
#include "proscenia/assets/clr_metadata_probe.hpp"
#include "proscenia/assets/fsb5.hpp"
#include "proscenia/assets/fsb5_vorbis_ogg.hpp"
#include "proscenia/assets/lz4_block.hpp"
#include "proscenia/assets/lzma_block.hpp"
#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/assets/player_probe.hpp"
#include "proscenia/assets/serialized_file.hpp"
#include "proscenia/assets/shader_probe.hpp"
#include "proscenia/assets/texture_decoder.hpp"
#include "proscenia/assets/unity_version.hpp"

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
    proscenia::test::register_test("assets.unity_version_parse", [] {
        auto v1 = proscenia::UnityVersion::parse("2022.3.62f3");
        PROSCENIA_EXPECT(v1.has_value());
        PROSCENIA_EXPECT(v1.value().major == 2022u);
        PROSCENIA_EXPECT(v1.value().minor == 3u);
        PROSCENIA_EXPECT(v1.value().patch == 62u);
        PROSCENIA_EXPECT(v1.value().release_type == 'f');
        PROSCENIA_EXPECT(v1.value().build == 3u);
        PROSCENIA_EXPECT(v1.value().line_key() == "2022.3");

        auto v2 = proscenia::UnityVersion::parse("6000.0.85f2");
        PROSCENIA_EXPECT(v2.has_value());
        PROSCENIA_EXPECT(v2.value().major == 6000u);
        PROSCENIA_EXPECT(v2.value().line_key() == "6000.0");

        PROSCENIA_EXPECT(!proscenia::UnityVersion::parse("invalid").has_value());
        PROSCENIA_EXPECT(!proscenia::UnityVersion::parse("").has_value());
    });

    proscenia::test::register_test("assets.binary_reader_bounds", [] {
        std::vector<uint8_t> data{0x01, 0x02, 0x03, 0x04};
        proscenia::BinaryReader r(data, proscenia::ByteOrder::Little);
        auto v = r.read_u32();
        PROSCENIA_EXPECT(v.has_value() && v.value() == 0x04030201u);
        PROSCENIA_EXPECT(!r.read_u8().has_value());
    });

    proscenia::test::register_test("assets.serialized_file_v22_synthetic", [] {
        auto raw = make_synthetic_sf_v22("2022.3.62f3");
        auto sf_r = proscenia::SerializedFile::parse(raw);
        PROSCENIA_EXPECT(sf_r.has_value());
        if (!sf_r.has_value()) {
            return;
        }
        const auto& sf = sf_r.value();
        PROSCENIA_EXPECT(sf.header.format_version == 22u);
        PROSCENIA_EXPECT(sf.unity_version.line_key() == "2022.3");
        PROSCENIA_EXPECT(sf.target_platform == 19);
        PROSCENIA_EXPECT(sf.types.size() == 1u);
        PROSCENIA_EXPECT(sf.objects.size() == 1u);
        PROSCENIA_EXPECT(sf.objects[0].path_id == 101);
        PROSCENIA_EXPECT(sf.objects[0].class_id == 1);
        PROSCENIA_EXPECT(sf.externals.size() == 1u);
        PROSCENIA_EXPECT(sf.externals[0].path_name == "sharedassets0.assets");

        // Truncated buffer must fail cleanly.
        std::vector<uint8_t> truncated(raw.begin(), raw.begin() + 20);
        PROSCENIA_EXPECT(!proscenia::SerializedFile::parse(truncated).has_value());
    });

    proscenia::test::register_test("assets.unityfs_header_probe", [] {
        auto raw = make_synthetic_unityfs("6000.0.85f2");
        auto hdr_r = proscenia::AssetBundleHeader::probe(raw);
        PROSCENIA_EXPECT(hdr_r.has_value());
        PROSCENIA_EXPECT(hdr_r.value().signature == "UnityFS");
        PROSCENIA_EXPECT(hdr_r.value().format_version == 8u);
        PROSCENIA_EXPECT(hdr_r.value().engine_version.line_key() == "6000.0");
        PROSCENIA_EXPECT(hdr_r.value().info_compression == proscenia::BundleCompressionKind::Lz4);
        PROSCENIA_EXPECT(hdr_r.value().blocks_info_at_end);
    });

    proscenia::test::register_test("assets.player_probe_variants", [] {
        const fs::path base = fs::temp_directory_path() / "proscenia_probe_test";
        std::error_code ec;
        fs::remove_all(base, ec);

        // 1. Win64 Mono
        const fs::path mono64 = base / "mono64";
        write_bytes(mono64 / "UnityPlayer.dll", make_minimal_pe(0x8664u));
        write_bytes(mono64 / "Demo_Data" / "Managed" / "Assembly-CSharp.dll", {0x4D, 0x5A});
        write_bytes(mono64 / "Demo_Data" / "globalgamemanagers", make_synthetic_sf_v22("2022.3.62f3"));
        auto r1 = proscenia::probe_player_directory(mono64.string());
        PROSCENIA_EXPECT(r1.has_value());
        PROSCENIA_EXPECT(r1.value().platform == proscenia::DetectedPlatform::Windows);
        PROSCENIA_EXPECT(r1.value().pointer_bits == 64u);
        PROSCENIA_EXPECT(r1.value().scripting_backend == proscenia::DetectedScriptingBackend::Mono);
        PROSCENIA_EXPECT(r1.value().support == proscenia::PlayerSupportStatus::SupportedTarget);
        PROSCENIA_EXPECT(r1.value().unity_version.line_key() == "2022.3");

        // 2. Win64 IL2CPP
        const fs::path il2cpp64 = base / "il2cpp64";
        write_bytes(il2cpp64 / "UnityPlayer.dll", make_minimal_pe(0x8664u));
        write_bytes(il2cpp64 / "GameAssembly.dll", make_minimal_pe(0x8664u));
        write_bytes(il2cpp64 / "Demo_Data" / "il2cpp_data" / "Metadata" / "global-metadata.dat", {0});
        auto r2 = proscenia::probe_player_directory(il2cpp64.string());
        PROSCENIA_EXPECT(r2.has_value());
        PROSCENIA_EXPECT(r2.value().scripting_backend == proscenia::DetectedScriptingBackend::Il2Cpp);
        PROSCENIA_EXPECT(r2.value().support == proscenia::PlayerSupportStatus::UnsupportedScriptingBackend);

        // 3. Win32 Mono (legacy Mono/ layout)
        const fs::path mono32 = base / "mono32";
        write_bytes(mono32 / "UnityPlayer.dll", make_minimal_pe(0x014Cu));
        fs::create_directories(mono32 / "Mono");
        write_bytes(mono32 / "Demo_Data" / "Managed" / "Assembly-CSharp.dll", {0x4D, 0x5A});
        auto r3 = proscenia::probe_player_directory(mono32.string());
        PROSCENIA_EXPECT(r3.has_value());
        PROSCENIA_EXPECT(r3.value().pointer_bits == 32u);
        PROSCENIA_EXPECT(r3.value().scripting_backend == proscenia::DetectedScriptingBackend::Mono);
        PROSCENIA_EXPECT(r3.value().has_mono_dir);
        PROSCENIA_EXPECT(!r3.value().has_mono_bleeding_edge);
        PROSCENIA_EXPECT(r3.value().support == proscenia::PlayerSupportStatus::SupportedTarget);

        // 3b. Win32 IL2CPP remains unsupported.
        const fs::path il2cpp32 = base / "il2cpp32";
        write_bytes(il2cpp32 / "UnityPlayer.dll", make_minimal_pe(0x014Cu));
        write_bytes(il2cpp32 / "GameAssembly.dll", make_minimal_pe(0x014Cu));
        write_bytes(il2cpp32 / "Demo_Data" / "il2cpp_data" / "Metadata" / "global-metadata.dat",
                    {0});
        auto r3b = proscenia::probe_player_directory(il2cpp32.string());
        PROSCENIA_EXPECT(r3b.has_value());
        PROSCENIA_EXPECT(r3b.value().pointer_bits == 32u);
        PROSCENIA_EXPECT(r3b.value().support == proscenia::PlayerSupportStatus::UnsupportedArchitecture);

        // 4. Android APK layout
        const fs::path droid = base / "android";
        fs::create_directories(droid / "assets" / "bin" / "Data");
        auto r4 = proscenia::probe_player_directory(droid.string());
        PROSCENIA_EXPECT(r4.has_value());
        PROSCENIA_EXPECT(r4.value().platform == proscenia::DetectedPlatform::Android);
        PROSCENIA_EXPECT(r4.value().support == proscenia::PlayerSupportStatus::UnsupportedPlatform);

        fs::remove_all(base, ec);
    });

    proscenia::test::register_test("assets.object_decoders_synthetic", [] {
        // MonoScript
        std::vector<uint8_t> ms_buf;
        push_aligned_str(ms_buf, "DialogueRunner");
        push_i32_le(ms_buf, 10);
        push_zeros(ms_buf, 16);
        push_aligned_str(ms_buf, "DialogueRunner");
        push_aligned_str(ms_buf, "Game.Story");
        push_aligned_str(ms_buf, "Assembly-CSharp");
        auto ms_r = proscenia::decode_mono_script(ms_buf);
        PROSCENIA_EXPECT(ms_r.has_value());
        PROSCENIA_EXPECT(ms_r.value().assembly_name == "Assembly-CSharp");
        PROSCENIA_EXPECT(ms_r.value().namespace_name == "Game.Story");
        PROSCENIA_EXPECT(ms_r.value().execution_order == 10);

        // GameObject
        std::vector<uint8_t> go_buf;
        push_u32_le(go_buf, 1);
        push_i32_le(go_buf, 0);
        push_u64_le(go_buf, 42);
        push_u32_le(go_buf, 5); // layer = UI
        push_aligned_str(go_buf, "MainCanvas");
        push_u16_le(go_buf, 0);
        push_u8(go_buf, 1);
        auto go_r = proscenia::decode_game_object(go_buf);
        PROSCENIA_EXPECT(go_r.has_value());
        PROSCENIA_EXPECT(go_r.value().name == "MainCanvas");
        PROSCENIA_EXPECT(go_r.value().layer == 5u);
        PROSCENIA_EXPECT(go_r.value().is_active);
        PROSCENIA_EXPECT(go_r.value().components.size() == 1u);
        PROSCENIA_EXPECT(go_r.value().components[0].path_id == 42);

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
        auto tr_r = proscenia::decode_transform(tr_buf);
        PROSCENIA_EXPECT(tr_r.has_value());
        PROSCENIA_EXPECT(tr_r.value().game_object.path_id == 7);
        PROSCENIA_EXPECT_NEAR(tr_r.value().local_position.y, 2.0f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(tr_r.value().local_position.z, -3.0f, 1e-5f);

        // TextAsset
        std::vector<uint8_t> ta_buf;
        push_aligned_str(ta_buf, "intro.nani");
        push_aligned_str(ta_buf, "hello");
        auto ta_r = proscenia::decode_text_asset(ta_buf);
        PROSCENIA_EXPECT(ta_r.has_value());
        PROSCENIA_EXPECT(ta_r.value().name == "intro.nani");
        PROSCENIA_EXPECT(ta_r.value().script.size() == 5u);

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
        auto ac_r = proscenia::decode_audio_clip_meta(ac_buf);
        PROSCENIA_EXPECT(ac_r.has_value());
        PROSCENIA_EXPECT(ac_r.value().name == "bgm_title");
        PROSCENIA_EXPECT(ac_r.value().frequency == 48000);
        PROSCENIA_EXPECT(ac_r.value().compression_format == 1);
        PROSCENIA_EXPECT(ac_r.value().resource_source == "resources.resource");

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
        auto v6 = proscenia::UnityVersion::parse("6000.3.11f1");
        PROSCENIA_EXPECT(v6.has_value());
        auto tex_r = proscenia::decode_texture2d_meta(tex_buf, v6.value());
        PROSCENIA_EXPECT(tex_r.has_value());
        if (tex_r.has_value()) {
            PROSCENIA_EXPECT(tex_r.value().name == "Atlas");
            PROSCENIA_EXPECT(tex_r.value().width == 1024 && tex_r.value().height == 512);
            PROSCENIA_EXPECT(tex_r.value().texture_format == 25);
            PROSCENIA_EXPECT(tex_r.value().stream_data.path == "resources.assets.resS");
            PROSCENIA_EXPECT(tex_r.value().stream_data.offset == 4096u);
        }

        // read_file_prefix must succeed on files larger than prefix_bytes.
        const fs::path big_path = fs::temp_directory_path() / "proscenia_prefix_test.bin";
        std::vector<uint8_t> big(8192, 0xAB);
        big[0] = 'M';
        big[1] = 'Z';
        write_bytes(big_path, big);
        auto pref_r = proscenia::read_file_prefix(big_path.string(), 64u);
        PROSCENIA_EXPECT(pref_r.has_value());
        PROSCENIA_EXPECT(pref_r.value().size() == 64u);
        PROSCENIA_EXPECT(pref_r.value()[0] == 'M' && pref_r.value()[1] == 'Z');
        std::error_code ec2;
        fs::remove(big_path, ec2);
    });

    proscenia::test::register_test("assets.texture_decoder_bc1_bc3", [] {
        // Alpha8 (2x2)
        std::vector<uint8_t> a8{0, 64, 128, 255};
        auto r_a8 = proscenia::decode_texture_to_rgba8(a8, 2, 2, 1);
        PROSCENIA_EXPECT(r_a8.has_value());
        PROSCENIA_EXPECT(r_a8.value().pixels[3] == 0 && r_a8.value().pixels[15] == 255);

        // RGB24 (1x1)
        std::vector<uint8_t> rgb{10, 20, 30};
        auto r_rgb = proscenia::decode_texture_to_rgba8(rgb, 1, 1, 3);
        PROSCENIA_EXPECT(r_rgb.has_value());
        PROSCENIA_EXPECT(r_rgb.value().pixels[0] == 10 && r_rgb.value().pixels[1] == 20 &&
                      r_rgb.value().pixels[2] == 30 && r_rgb.value().pixels[3] == 255);

        // DXT1 4x4 block: c0=0xF800 (pure red, > c1=0x001F pure blue), all indices=0
        std::vector<uint8_t> bc1{0x00, 0xF8, 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00};
        auto r_bc1 = proscenia::decode_texture_to_rgba8(bc1, 4, 4, 10);
        PROSCENIA_EXPECT(r_bc1.has_value());
        PROSCENIA_EXPECT(r_bc1.value().pixels[0] == 255 && r_bc1.value().pixels[1] == 0 &&
                      r_bc1.value().pixels[2] == 0 && r_bc1.value().pixels[3] == 255);

        // DXT1 transparent mode (c0 <= c1): index 3 -> transparent black (0,0,0,0)
        std::vector<uint8_t> bc1_t{0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        auto r_bc1t = proscenia::decode_texture_to_rgba8(bc1_t, 4, 4, 10);
        PROSCENIA_EXPECT(r_bc1t.has_value());
        PROSCENIA_EXPECT(r_bc1t.value().pixels[3] == 0);

        // DXT5 4x4 block: alpha a0=200, a1=100, all indices=0 -> alpha=200; color pure red
        std::vector<uint8_t> bc3{200, 100, 0, 0, 0, 0, 0, 0,
                                 0x00, 0xF8, 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00};
        auto r_bc3 = proscenia::decode_texture_to_rgba8(bc3, 4, 4, 12);
        PROSCENIA_EXPECT(r_bc3.has_value());
        PROSCENIA_EXPECT(r_bc3.value().pixels[0] == 255 && r_bc3.value().pixels[3] == 200);
        PROSCENIA_EXPECT(!proscenia::decode_texture_to_rgba8(bc3, 4, 4, 999).has_value());
    });

    proscenia::test::register_test("assets.database_texture_flips_unity_bottom_up", [] {
        // Synthetic 2x2 RGBA32 payload in Unity bottom-to-top order:
        // row 0 (bottom) = green, row 1 (top) = red.
        std::vector<uint8_t> payload{
            0, 255, 0, 255,   0, 255, 0, 255,
            255, 0, 0, 255,   255, 0, 0, 255,
        };
        proscenia::LoadedSerializedFile owner{};
        proscenia::Texture2DMeta meta{};
        meta.name = "flip_check";
        meta.width = 2;
        meta.height = 2;
        meta.texture_format = 4; // RGBA32
        meta.image_data_offset = 0;
        meta.image_data_size = static_cast<uint32_t>(payload.size());

        proscenia::AssetDatabase db(".");
        auto dec_r = db.decode_texture_rgba8(owner, meta, payload);
        PROSCENIA_EXPECT(dec_r.has_value());
        if (!dec_r) return;
        const auto& px = dec_r.value().pixels;
        // Top row (y=0) must now be red; bottom row (y=1) must be green.
        PROSCENIA_EXPECT(px[0] == 255 && px[1] == 0 && px[2] == 0 && px[3] == 255);
        PROSCENIA_EXPECT(px[8] == 0 && px[9] == 255 && px[10] == 0 && px[11] == 255);
    });

    proscenia::test::register_test("assets.fsb5_parse_synthetic", [] {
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
        PROSCENIA_EXPECT(fsb.size() == 60u);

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

        auto bank_r = proscenia::Fsb5Bank::parse(fsb);
        PROSCENIA_EXPECT(bank_r.has_value());
        if (bank_r.has_value()) {
            const auto& b = bank_r.value();
            PROSCENIA_EXPECT(b.version == 1u);
            PROSCENIA_EXPECT(b.mode == proscenia::Fsb5Mode::Vorbis);
            PROSCENIA_EXPECT(b.samples.size() == 1u);
            PROSCENIA_EXPECT(b.samples[0].name == "voice_01");
            PROSCENIA_EXPECT(b.samples[0].frequency == 48000u);
            PROSCENIA_EXPECT(b.samples[0].channels == 2u);
            PROSCENIA_EXPECT(b.samples[0].samples == 1024u);
            PROSCENIA_EXPECT(b.samples[0].data_size == 256u);
            PROSCENIA_EXPECT(b.samples[0].has_vorbis_meta &&
                          b.samples[0].vorbis_crc32 == 0x12345678u);
        }
    });

    proscenia::test::register_test("assets.fsb5_vorbis_ogg_rebuild_synthetic", [] {
        proscenia::Fsb5Sample sample{};
        sample.channels = 2u;
        sample.frequency = 48000u;
        sample.samples = 1024u;
        std::vector<uint8_t> setup{0x05, 'v', 'o', 'r', 'b', 'i', 's', 0x00, 0x01};
        std::vector<uint8_t> payload{0x04, 0x00, 0xAA, 0xBB, 0xCC, 0xDD, 0x00, 0x00};

        auto ogg_r = proscenia::rebuild_fsb5_vorbis_to_ogg(sample, payload, setup);
        PROSCENIA_EXPECT(ogg_r.has_value());
        if (ogg_r) {
            const auto& o = ogg_r.value();
            PROSCENIA_EXPECT(o.size() > 64u);
            PROSCENIA_EXPECT(o[0] == 'O' && o[1] == 'g' && o[2] == 'g' && o[3] == 'S');
            PROSCENIA_EXPECT(o[5] == 0x02u); // BOS flag on page 0
        }
        // Invalid setup packet must fail cleanly.
        std::vector<uint8_t> bad_setup{0x01, 'b', 'a', 'd'};
        PROSCENIA_EXPECT(!proscenia::rebuild_fsb5_vorbis_to_ogg(sample, payload, bad_setup).has_value());
    });

    proscenia::test::register_test("assets.fsb5_builtin_vorbis_headers", [] {
        PROSCENIA_EXPECT(proscenia::builtin_fsb5_vorbis_setup_header_count() == 161u);

        // Unknown CRC must return std::nullopt.
        PROSCENIA_EXPECT(!proscenia::lookup_builtin_fsb5_vorbis_setup_header(0x00000000u).has_value());

        // Common Unity/FMOD setup header CRCs (including manosaba's 0x6d39bf3e).
        const struct {
            uint32_t crc;
            size_t expected_len;
        } kCases[] = {
            {0x6d39bf3eu, 3908u},
            {0x20591e7au, 4225u},
            {0x69ef6302u, 3861u},
            {0xbe82e3b1u, 3683u},
        };
        for (const auto& tc : kCases) {
            auto hdr = proscenia::lookup_builtin_fsb5_vorbis_setup_header(tc.crc);
            PROSCENIA_EXPECT(hdr.has_value());
            if (!hdr) continue;
            PROSCENIA_EXPECT(hdr->size() == tc.expected_len);
            PROSCENIA_EXPECT(hdr->size() >= 7u && (*hdr)[0] == 0x05u &&
                             std::memcmp(hdr->data() + 1u, "vorbis", 6u) == 0);
        }

        // Rebuild a valid Ogg Vorbis container using the built-in 0x6d39bf3e setup header.
        auto hdr_manosaba = proscenia::lookup_builtin_fsb5_vorbis_setup_header(0x6d39bf3eu);
        PROSCENIA_EXPECT(hdr_manosaba.has_value());
        if (hdr_manosaba) {
            proscenia::Fsb5Sample sample{};
            sample.channels = 2u;
            sample.frequency = 48000u;
            sample.samples = 1024u;
            sample.vorbis_crc32 = 0x6d39bf3eu;
            sample.has_vorbis_meta = true;
            std::vector<uint8_t> payload{0x04, 0x00, 0xAA, 0xBB, 0xCC, 0xDD, 0x00, 0x00};
            auto ogg_r = proscenia::rebuild_fsb5_vorbis_to_ogg(sample, payload, *hdr_manosaba);
            PROSCENIA_EXPECT(ogg_r.has_value());
            if (ogg_r) {
                const auto& o = ogg_r.value();
                PROSCENIA_EXPECT(o.size() > hdr_manosaba->size() + 64u);
                PROSCENIA_EXPECT(o[0] == 'O' && o[1] == 'g' && o[2] == 'g' && o[3] == 'S');
                PROSCENIA_EXPECT(o[5] == 0x02u);
            }
        }
    });

    proscenia::test::register_test("assets.ugui_and_manager_decoders_synthetic", [] {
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
        auto cg_r = proscenia::decode_canvas_group(cg_buf);
        PROSCENIA_EXPECT(cg_r.has_value());
        if (cg_r.has_value()) {
            PROSCENIA_EXPECT_NEAR(cg_r.value().alpha, 0.5f, 1e-5f);
            PROSCENIA_EXPECT(cg_r.value().interactable && !cg_r.value().blocks_raycasts &&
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
        auto mb_r = proscenia::decode_mono_behaviour_header(mb_buf);
        PROSCENIA_EXPECT(mb_r.has_value());
        if (mb_r.has_value()) {
            PROSCENIA_EXPECT(mb_r.value().game_object.path_id == 12);
            PROSCENIA_EXPECT(mb_r.value().script.file_id == 1 && mb_r.value().script.path_id == 300);
            PROSCENIA_EXPECT(mb_r.value().custom_data_offset == mb_buf.size() - 4u);
        }

        // ResourceManager
        std::vector<uint8_t> rm_buf;
        push_u32_le(rm_buf, 1);
        push_aligned_str(rm_buf, "ui/title");
        push_i32_le(rm_buf, 4);
        push_u64_le(rm_buf, 77);
        auto rm_r = proscenia::decode_resource_manager(rm_buf);
        PROSCENIA_EXPECT(rm_r.has_value());
        if (rm_r.has_value()) {
            PROSCENIA_EXPECT(rm_r.value().entries.size() == 1u);
            PROSCENIA_EXPECT(rm_r.value().entries[0].first == "ui/title");
            PROSCENIA_EXPECT(rm_r.value().entries[0].second.path_id == 77);
        }
    });

    proscenia::test::register_test("assets.sprite_renderer_decode_versioned", [] {
        auto make_sr = [&](size_t u8_flags) {
            std::vector<uint8_t> buf;
            push_i32_le(buf, 0);
            push_u64_le(buf, 55); // m_GameObject
            buf.push_back(1u);    // m_Enabled
            push_zeros(buf, u8_flags);
            while ((buf.size() % 4u) != 0u) buf.push_back(0u);
            push_u32_le(buf, 1u); // m_RenderingLayerMask (Unity 2018.1+)
            push_i32_le(buf, 0);  // m_RendererPriority (Unity 2018.3+)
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

        auto v2022 = proscenia::UnityVersion::parse("2022.3.10f1").value();
        auto r22 = proscenia::decode_sprite_renderer(make_sr(9u), v2022, false);
        PROSCENIA_EXPECT(r22.has_value());
        if (r22.has_value()) {
            PROSCENIA_EXPECT(r22.value().game_object.path_id == 55);
            PROSCENIA_EXPECT(r22.value().enabled);
            PROSCENIA_EXPECT(r22.value().sorting_layer_id == 7);
            PROSCENIA_EXPECT(r22.value().sorting_order == 5);
            PROSCENIA_EXPECT(r22.value().sprite.file_id == 2 && r22.value().sprite.path_id == 99);
            PROSCENIA_EXPECT_NEAR(r22.value().color.g, 0.5f, 1e-5f);
            PROSCENIA_EXPECT(r22.value().flip_x && !r22.value().flip_y);
        }

        auto v6000 = proscenia::UnityVersion::parse("6000.3.11f1").value();
        auto r6 = proscenia::decode_sprite_renderer(make_sr(12u), v6000, false);
        PROSCENIA_EXPECT(r6.has_value());
        if (r6.has_value()) {
            PROSCENIA_EXPECT(r6.value().sorting_order == 5);
            PROSCENIA_EXPECT(r6.value().sprite.path_id == 99);
            PROSCENIA_EXPECT(r6.value().flip_x);
        }
    });

    proscenia::test::register_test("assets.lz4_block_decompress", [] {
        // Literal "abcd" (4) + match offset=4, len=8 (token=0x44 -> lit=4, match=4+4=8) -> "abcdabcdabcd"
        std::vector<uint8_t> comp{0x44, 'a', 'b', 'c', 'd', 0x04, 0x00};
        auto out_r = proscenia::decompress_lz4_block(comp, 12u);
        PROSCENIA_EXPECT(out_r.has_value());
        if (out_r.has_value()) {
            std::string s(out_r.value().begin(), out_r.value().end());
            PROSCENIA_EXPECT(s == "abcdabcdabcd");
        }
        // Invalid offset=0 must fail cleanly.
        std::vector<uint8_t> bad{0x40, 'a', 'b', 'c', 'd', 0x00, 0x00};
        PROSCENIA_EXPECT(!proscenia::decompress_lz4_block(bad, 8u).has_value());
    });

    proscenia::test::register_test("assets.lzma_block_decompress", [] {
        // Synthetic LZMA1 stream (5-byte props + range-coded stream) for
        // "Proscenia LZMA1 test payload! " repeated 4 times (120 bytes).
        const std::vector<uint8_t> comp{
            0x5d, 0x00, 0x00, 0x80, 0x00, 0x00, 0x28, 0x1c, 0x89, 0xe7, 0x66, 0x78, 0x7a,
            0xd5, 0x11, 0x55, 0xa7, 0x25, 0xa8, 0x62, 0x89, 0x06, 0xb1, 0x96, 0x45, 0xcf,
            0x46, 0xfa, 0xb8, 0x57, 0xb8, 0xd1, 0xbd, 0x1b, 0xf3, 0xfc, 0xa0, 0x10, 0x64,
            0x12, 0x72, 0x65, 0xb7, 0xff, 0xff, 0xe3, 0x14, 0x80, 0x00,
        };
        auto out_r = proscenia::decompress_lzma_block(comp, 120u);
        PROSCENIA_EXPECT(out_r.has_value());
        if (out_r.has_value()) {
            const std::string got(out_r.value().begin(), out_r.value().end());
            const std::string unit = "Proscenia LZMA1 test payload! ";
            PROSCENIA_EXPECT(got == unit + unit + unit + unit);
        }
        // Truncated header and invalid props byte must fail cleanly.
        const std::vector<uint8_t> short_hdr{0x5d, 0x00, 0x00};
        PROSCENIA_EXPECT(!proscenia::decompress_lzma_block(short_hdr, 10u).has_value());
        std::vector<uint8_t> bad_props = comp;
        bad_props[0] = 0xFFu;
        PROSCENIA_EXPECT(!proscenia::decompress_lzma_block(bad_props, 120u).has_value());
    });

    proscenia::test::register_test("assets.unityfs_directory_extract", [] {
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

        auto dir_r = proscenia::AssetBundleDirectory::parse(bundle);
        PROSCENIA_EXPECT(dir_r.has_value());
        if (dir_r.has_value()) {
            PROSCENIA_EXPECT(dir_r.value().nodes.size() == 1u);
            auto node_r = dir_r.value().extract_node(bundle, "CAB-demo");
            PROSCENIA_EXPECT(node_r.has_value());
            if (node_r.has_value()) {
                std::string got(node_r.value().begin(), node_r.value().end());
                PROSCENIA_EXPECT(got == payload);
            }
            const auto tmp_path = std::filesystem::temp_directory_path() / "proscenia_reg_bundle.ab";
            {
                std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
                ofs.write(reinterpret_cast<const char*>(bundle.data()),
                          static_cast<std::streamsize>(bundle.size()));
            }
            proscenia::AssetDatabase db(".");
            proscenia::SerializedFile empty_sf{};
            auto reg_r = db.register_bundle_file("CAB-demo", tmp_path.string(), dir_r.value(), {},
                                                 std::move(empty_sf));
            PROSCENIA_EXPECT(reg_r.has_value());
            PROSCENIA_EXPECT(db.load_file("cab-demo").has_value());
            auto slice_r = db.read_stream_slice("archive:/CAB-demo/CAB-demo", 0u, 5u);
            PROSCENIA_EXPECT(slice_r.has_value());
            if (slice_r.has_value()) {
                PROSCENIA_EXPECT(std::string(slice_r.value().begin(), slice_r.value().end()) ==
                                 payload.substr(0u, 5u));
            }
            std::error_code ec;
            std::filesystem::remove(tmp_path, ec);
        }
    });

    proscenia::test::register_test("assets.boot_manifests_parse", [] {
        const std::string sa_json = R"({"names":["Assembly-CSharp.dll","DOTween.dll"],"types":[16,16]})";
        auto sa_r = proscenia::parse_scripting_assemblies(sa_json);
        PROSCENIA_EXPECT(sa_r.has_value());
        if (sa_r) {
            PROSCENIA_EXPECT(sa_r.value().names.size() == 2u);
            PROSCENIA_EXPECT(sa_r.value().names[1] == "DOTween.dll");
            PROSCENIA_EXPECT(sa_r.value().types.size() == 2u && sa_r.value().types[0] == 16);
        }

        const std::string ri_json =
            R"({"root":[{"assemblyName":"Elringus.Naninovel.Runtime","nameSpace":"Naninovel","className":"RuntimeInitializer","methodName":"OnApplicationLoaded","loadTypes":0,"isUnityClass":false}]})";
        auto ri_r = proscenia::parse_runtime_initialize_on_loads(ri_json);
        PROSCENIA_EXPECT(ri_r.has_value());
        if (ri_r) {
            PROSCENIA_EXPECT(ri_r.value().size() == 1u);
            PROSCENIA_EXPECT(ri_r.value()[0].class_name == "RuntimeInitializer");
            PROSCENIA_EXPECT(ri_r.value()[0].method_name == "OnApplicationLoaded");
            PROSCENIA_EXPECT(ri_r.value()[0].load_type == 0);
            PROSCENIA_EXPECT(!ri_r.value()[0].is_unity_class);
        }
    });

    proscenia::test::register_test("assets.shader_dxbc_scan_synthetic", [] {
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

        const auto scan = proscenia::scan_dxbc_containers(buf);
        PROSCENIA_EXPECT(scan.blobs.size() == 1u);
        if (scan.blobs.size() == 1u) {
            PROSCENIA_EXPECT(scan.blobs[0].offset_in_payload == 8u);
            PROSCENIA_EXPECT(scan.blobs[0].has_shex);
            PROSCENIA_EXPECT(scan.blobs[0].stage == proscenia::DxbcStage::Pixel);
            PROSCENIA_EXPECT(scan.blobs[0].major_version == 5u && scan.blobs[0].minor_version == 0u);
        }
    });

    proscenia::test::register_test("assets.shader_blob_table_lz4_extract", [] {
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

        auto tbl_r = proscenia::find_shader_blob_table(payload);
        PROSCENIA_EXPECT(tbl_r.has_value());
        if (tbl_r) {
            PROSCENIA_EXPECT(tbl_r.value().programs.size() == 1u);
            PROSCENIA_EXPECT(tbl_r.value().programs[0].platform == 4u);
            PROSCENIA_EXPECT(tbl_r.value().programs[0].decompressed_length == 52u);
        }

        auto ext_r = proscenia::extract_shader_dxbc(payload, 4u);
        PROSCENIA_EXPECT(ext_r.has_value());
        if (ext_r && ext_r.value().blobs.size() == 1u) {
            PROSCENIA_EXPECT(ext_r.value().blobs[0].stage == proscenia::DxbcStage::Vertex);
            PROSCENIA_EXPECT(ext_r.value().blobs[0].major_version == 4u);
        }
        PROSCENIA_EXPECT(!proscenia::extract_shader_dxbc(payload, 99u).has_value());

        // Pre-2019.3 flat 1D blob table (Unity 2018.2 layout).
        std::vector<uint8_t> payload_1d;
        push_zeros(payload_1d, 16u);
        push_u32_le(payload_1d, 1u); // platforms.size = 1
        push_u32_le(payload_1d, 4u); // D3D11
        push_u32_le(payload_1d, 1u);
        push_u32_le(payload_1d, 0u); // offsets[0]
        push_u32_le(payload_1d, 1u);
        push_u32_le(payload_1d, static_cast<uint32_t>(lz4.size())); // compressedLengths[0]
        push_u32_le(payload_1d, 1u);
        push_u32_le(payload_1d, static_cast<uint32_t>(dxbc.size())); // decompressedLengths[0]
        push_u32_le(payload_1d, static_cast<uint32_t>(lz4.size()));
        payload_1d.insert(payload_1d.end(), lz4.begin(), lz4.end());
        auto ext_1d = proscenia::extract_shader_dxbc(payload_1d, 4u);
        PROSCENIA_EXPECT(ext_1d.has_value());
        if (ext_1d && ext_1d.value().blobs.size() == 1u) {
            PROSCENIA_EXPECT(ext_1d.value().blobs[0].stage == proscenia::DxbcStage::Vertex);
        }

        // Synthesizing RDEF on a stripped DXBC must add a valid RDEF chunk detected by scan.
        auto patched = proscenia::synthesize_dxbc_rdef(dxbc);
        auto pscan = proscenia::scan_dxbc_containers(patched);
        PROSCENIA_EXPECT(pscan.blobs.size() == 1u);
        if (pscan.blobs.size() == 1u) {
            PROSCENIA_EXPECT(pscan.blobs[0].has_rdef);
            PROSCENIA_EXPECT(pscan.blobs[0].chunk_count == 2u);
        }
        // Calling again must be a no-op.
        PROSCENIA_EXPECT(proscenia::synthesize_dxbc_rdef(patched).size() == patched.size());
    });

    proscenia::test::register_test("assets.decode_material_tex_envs", [] {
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
        auto v6 = proscenia::UnityVersion::parse("6000.3.11f1");
        auto v2020 = proscenia::UnityVersion::parse("2020.3.48f1");
        PROSCENIA_EXPECT(v6.has_value() && v2020.has_value());
        auto m6 = proscenia::decode_material(build_mat(true), v6.value());
        PROSCENIA_EXPECT(m6.has_value());
        if (m6) {
            PROSCENIA_EXPECT(m6.value().name == "TestMat");
            PROSCENIA_EXPECT(m6.value().shader.path_id == 77);
            PROSCENIA_EXPECT(m6.value().tex_envs.size() == 1u);
            if (m6.value().tex_envs.size() == 1u) {
                const auto& te = m6.value().tex_envs[0];
                PROSCENIA_EXPECT(te.name == "_MainTex");
                PROSCENIA_EXPECT(te.texture.path_id == 232);
                PROSCENIA_EXPECT(te.scale.x == 2.0f && te.scale.y == 3.0f);
                PROSCENIA_EXPECT(te.offset.x == 0.25f && te.offset.y == 0.5f);
            }
        }
        auto m20 = proscenia::decode_material(build_mat(false), v2020.value());
        PROSCENIA_EXPECT(m20.has_value());
        if (m20) {
            PROSCENIA_EXPECT(m20.value().tex_envs.size() == 1u);
            if (m20.value().tex_envs.size() == 1u) {
                PROSCENIA_EXPECT(m20.value().tex_envs[0].texture.path_id == 232);
            }
        }
    });

    proscenia::test::register_test("assets.decode_font", [] {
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

        auto fr = proscenia::decode_font(buf);
        PROSCENIA_EXPECT(fr.has_value());
        if (fr) {
            PROSCENIA_EXPECT(fr.value().name == "TestFont");
            PROSCENIA_EXPECT_NEAR(fr.value().font_size, 16.0f, 1e-5f);
            PROSCENIA_EXPECT_NEAR(fr.value().line_spacing, 19.5f, 1e-5f);
            PROSCENIA_EXPECT(fr.value().font_data == fake_ttf);
            PROSCENIA_EXPECT(fr.value().font_names.size() == 1u &&
                          fr.value().font_names[0] == "Test Family");
        }
    });

    proscenia::test::register_test("assets.object_decoders_unity2018_2", [] {
        auto v2018 = proscenia::UnityVersion::parse("2018.2.19f1").value();
        auto v6000 = proscenia::UnityVersion::parse("6000.3.11f1").value();

        // Camera: 24B physical camera block in 2018.2 vs 64B in 6000.x.
        auto make_camera = [&](size_t phys_bytes) {
            std::vector<uint8_t> buf;
            push_i32_le(buf, 0);
            push_u64_le(buf, 86u);   // m_GameObject
            push_u8(buf, 1u);        // m_Enabled
            push_zeros(buf, 3u);     // align 4
            push_u32_le(buf, 2u);    // m_ClearFlags
            push_f32_le(buf, 0.1f);
            push_f32_le(buf, 0.2f);
            push_f32_le(buf, 0.3f);
            push_f32_le(buf, 1.0f);  // m_BackGroundColor
            push_zeros(buf, phys_bytes);
            push_f32_le(buf, 0.0f);
            push_f32_le(buf, 0.0f);
            push_f32_le(buf, 1.0f);
            push_f32_le(buf, 1.0f);  // m_NormalizedViewPortRect
            push_f32_le(buf, 0.3f);  // near
            push_f32_le(buf, 1002.0f); // far
            push_f32_le(buf, 60.0f); // fov
            push_u8(buf, 1u);        // orthographic
            push_zeros(buf, 3u);     // align 4
            push_f32_le(buf, 360.0f); // orthographic size
            push_f32_le(buf, 100.0f); // depth
            push_u32_le(buf, 0x37u);  // culling mask
            return buf;
        };
        auto cam18 = proscenia::decode_camera(make_camera(24u), v2018, false);
        PROSCENIA_EXPECT(cam18.has_value());
        if (cam18) {
            PROSCENIA_EXPECT(cam18.value().game_object.path_id == 86);
            PROSCENIA_EXPECT(cam18.value().enabled && cam18.value().orthographic);
            PROSCENIA_EXPECT_NEAR(cam18.value().orthographic_size, 360.0f, 1e-4f);
            PROSCENIA_EXPECT_NEAR(cam18.value().far_clip, 1002.0f, 1e-4f);
            PROSCENIA_EXPECT(cam18.value().culling_mask == 0x37u);
        }
        auto cam6_buf = make_camera(64u);
        auto cam6 = proscenia::decode_camera(cam6_buf, v6000, false);
        auto cam_def = proscenia::decode_camera(cam6_buf, false);
        PROSCENIA_EXPECT(cam6.has_value() && cam_def.has_value());
        if (cam6 && cam_def) {
            PROSCENIA_EXPECT_NEAR(cam6.value().orthographic_size, 360.0f, 1e-4f);
            PROSCENIA_EXPECT_NEAR(cam_def.value().orthographic_size, 360.0f, 1e-4f);
            PROSCENIA_EXPECT(cam6.value().culling_mask == 0x37u);
        }

        // Canvas: 55B in 2018.2 (no gammaSpace / updateRectTransformForStandalone) vs 63B in 6000.x.
        auto make_canvas = [&](bool modern_fields) {
            std::vector<uint8_t> buf;
            push_i32_le(buf, 0);
            push_u64_le(buf, 128u);  // m_GameObject
            push_u8(buf, 1u);        // m_Enabled
            push_zeros(buf, 3u);
            push_i32_le(buf, 1);     // m_RenderMode = ScreenSpaceCamera
            push_i32_le(buf, 0);
            push_u64_le(buf, 458u);  // m_Camera
            push_f32_le(buf, 1.0f);  // m_PlaneDistance
            push_u8(buf, 1u);        // m_PixelPerfect
            push_u8(buf, 1u);        // m_ReceivesEvents
            push_u8(buf, 0u);        // m_OverrideSorting
            push_u8(buf, 0u);        // m_OverridePixelPerfect
            push_f32_le(buf, 0.0f);  // m_SortingBucketNormalizedSize
            if (modern_fields) {
                push_u8(buf, 0u);    // m_VertexColorAlwaysGammaSpace
                push_zeros(buf, 3u);
            }
            push_i32_le(buf, 25);    // m_AdditionalShaderChannelsFlag
            if (modern_fields) {
                push_i32_le(buf, 0); // m_UpdateRectTransformForStandalone
            }
            push_i32_le(buf, 7);     // m_SortingLayerID
            push_u16_le(buf, 3u);    // m_SortingOrder
            push_u8(buf, 2u);        // m_TargetDisplay
            return buf;
        };
        auto cv18_buf = make_canvas(false);
        PROSCENIA_EXPECT(cv18_buf.size() == 55u);
        auto cv18 = proscenia::decode_canvas(cv18_buf, v2018, false);
        PROSCENIA_EXPECT(cv18.has_value());
        if (cv18) {
            PROSCENIA_EXPECT(cv18.value().camera.path_id == 458);
            PROSCENIA_EXPECT(cv18.value().sorting_layer_id == 7);
            PROSCENIA_EXPECT(cv18.value().sorting_order == 3);
            PROSCENIA_EXPECT(cv18.value().target_display == 2);
        }
        auto cv6_buf = make_canvas(true);
        PROSCENIA_EXPECT(cv6_buf.size() == 63u);
        auto cv6 = proscenia::decode_canvas(cv6_buf, v6000, false);
        auto cv_def = proscenia::decode_canvas(cv6_buf, false);
        PROSCENIA_EXPECT(cv6.has_value() && cv_def.has_value());
        if (cv6 && cv_def) {
            PROSCENIA_EXPECT(cv6.value().sorting_layer_id == 7 && cv_def.value().sorting_order == 3);
        }

        // Texture2D: 2018.2 has no m_IsPreProcessed; m_IsReadable shares 4B slot with m_StreamingMipmaps.
        std::vector<uint8_t> tex18;
        push_aligned_str(tex18, "UISprite");
        push_i32_le(tex18, 4);         // m_ForcedFallbackFormat
        push_u8(tex18, 0u);            // m_DownscaleFallback
        push_zeros(tex18, 3u);         // align 4
        push_i32_le(tex18, 32);        // width
        push_i32_le(tex18, 32);        // height
        push_u32_le(tex18, 4u);        // completeImageSize
        push_i32_le(tex18, 4);         // RGBA32
        push_i32_le(tex18, 1);         // mipCount
        push_u8(tex18, 1u);            // m_IsReadable
        push_u8(tex18, 0u);            // m_StreamingMipmaps
        push_zeros(tex18, 2u);         // align 4
        push_i32_le(tex18, 0);         // m_StreamingMipmapsPriority
        push_i32_le(tex18, 1);         // m_ImageCount
        push_i32_le(tex18, 2);         // m_TextureDimension
        push_zeros(tex18, 24u);        // GLTextureSettings
        push_i32_le(tex18, 6);         // m_LightmapFormat
        push_i32_le(tex18, 1);         // m_ColorSpace
        push_u32_le(tex18, 0u);        // inline image data len
        push_u32_le(tex18, 128u);      // StreamingInfo.offset (u32 pre-2020.1)
        push_u32_le(tex18, 4096u);     // StreamingInfo.size
        push_aligned_str(tex18, "sharedassets0.assets.resS");
        auto tm18 = proscenia::decode_texture2d_meta(tex18, v2018, false);
        PROSCENIA_EXPECT(tm18.has_value());
        if (tm18) {
            PROSCENIA_EXPECT(tm18.value().name == "UISprite");
            PROSCENIA_EXPECT(tm18.value().width == 32 && tm18.value().height == 32);
            PROSCENIA_EXPECT(tm18.value().texture_format == 4);
            PROSCENIA_EXPECT(tm18.value().is_readable);
            PROSCENIA_EXPECT(tm18.value().stream_data.offset == 128u);
            PROSCENIA_EXPECT(tm18.value().stream_data.size == 4096u);
            PROSCENIA_EXPECT(tm18.value().stream_data.path == "sharedassets0.assets.resS");
        }

        // Texture2D: Unity 2022.3 packs m_DownscaleFallback (1B) + m_IsAlphaChannelOptional (1B)
        // before a single align(4), followed by m_MipsStripped (i32), m_IsPreProcessed (1B) +
        // m_IgnoreMipmapLimit (1B) + align(4), m_MipmapLimitGroupName, and m_PlatformBlob.
        auto v2022 = proscenia::UnityVersion::parse("2022.3.62f3c1");
        PROSCENIA_EXPECT(v2022.has_value());
        std::vector<uint8_t> tex22;
        push_aligned_str(tex22, "Menu_Background");
        push_i32_le(tex22, 4);         // m_ForcedFallbackFormat
        push_u8(tex22, 0u);            // m_DownscaleFallback
        push_u8(tex22, 1u);            // m_IsAlphaChannelOptional (same 4B slot!)
        push_zeros(tex22, 2u);         // align 4
        push_i32_le(tex22, 1920);      // m_Width
        push_i32_le(tex22, 1080);      // m_Height
        push_u32_le(tex22, 1036800u);  // m_CompleteImageSize
        push_i32_le(tex22, 0);         // m_MipsStripped
        push_i32_le(tex22, 10);        // DXT1
        push_i32_le(tex22, 1);         // mipCount
        push_u8(tex22, 0u);            // m_IsReadable
        push_u8(tex22, 0u);            // m_IsPreProcessed
        push_u8(tex22, 0u);            // m_IgnoreMipmapLimit
        push_u8(tex22, 0u);            // align 4
        push_aligned_str(tex22, "");   // m_MipmapLimitGroupName
        push_u8(tex22, 0u);            // m_StreamingMipmaps
        push_zeros(tex22, 3u);         // pad
        push_i32_le(tex22, 0);         // m_StreamingMipmapsPriority
        push_i32_le(tex22, 1);         // m_ImageCount
        push_i32_le(tex22, 2);         // m_TextureDimension
        push_zeros(tex22, 24u);        // GLTextureSettings
        push_i32_le(tex22, 6);         // m_LightmapFormat
        push_i32_le(tex22, 1);         // m_ColorSpace
        push_u32_le(tex22, 0u);        // m_PlatformBlob len
        push_u32_le(tex22, 0u);        // inline image data len
        push_u64_le(tex22, 398224u);   // StreamingInfo.offset (u64)
        push_u32_le(tex22, 1036800u);  // StreamingInfo.size
        push_aligned_str(tex22, "sharedassets0.assets.resS");
        auto tm22 = proscenia::decode_texture2d_meta(tex22, v2022.value(), false);
        PROSCENIA_EXPECT(tm22.has_value());
        if (tm22) {
            PROSCENIA_EXPECT(tm22.value().name == "Menu_Background");
            PROSCENIA_EXPECT(tm22.value().width == 1920 && tm22.value().height == 1080);
            PROSCENIA_EXPECT(tm22.value().texture_format == 10);
            PROSCENIA_EXPECT(!tm22.value().is_readable);
            PROSCENIA_EXPECT(tm22.value().stream_data.offset == 398224u);
            PROSCENIA_EXPECT(tm22.value().stream_data.size == 1036800u);
            PROSCENIA_EXPECT(tm22.value().stream_data.path == "sharedassets0.assets.resS");
        }

        // SpriteRenderer: 2018.2 has 6 u8 flags + align(4) + u32 m_RenderingLayerMask.
        std::vector<uint8_t> sr18;
        push_i32_le(sr18, 0);
        push_u64_le(sr18, 1u);       // m_GameObject
        push_u8(sr18, 1u);           // m_Enabled
        push_zeros(sr18, 6u);        // 6 u8 flags
        push_u8(sr18, 0u);           // align 4
        push_u32_le(sr18, 0xFFFFFFFFu); // m_RenderingLayerMask
        push_zeros(sr18, 36u);       // lightmap indices + 2 Vec4
        push_u32_le(sr18, 1u);       // 1 material
        push_zeros(sr18, 12u);       // material PPtr
        push_zeros(sr18, 40u);       // static batch + probe anchor + light probe override
        push_i32_le(sr18, 3);        // m_SortingLayerID
        push_u16_le(sr18, 0u);       // m_SortingLayer
        push_u16_le(sr18, 9u);       // m_SortingOrder
        push_i32_le(sr18, 2);
        push_u64_le(sr18, 56u);      // m_Sprite
        push_f32_le(sr18, 1.0f);
        push_f32_le(sr18, 1.0f);
        push_f32_le(sr18, 1.0f);
        push_f32_le(sr18, 0.5f);     // m_Color
        push_u8(sr18, 0u);           // m_FlipX
        push_u8(sr18, 1u);           // m_FlipY
        auto sr_r = proscenia::decode_sprite_renderer(sr18, v2018, false);
        PROSCENIA_EXPECT(sr_r.has_value());
        if (sr_r) {
            PROSCENIA_EXPECT(sr_r.value().sorting_layer_id == 3);
            PROSCENIA_EXPECT(sr_r.value().sorting_order == 9);
            PROSCENIA_EXPECT(sr_r.value().sprite.path_id == 56);
            PROSCENIA_EXPECT_NEAR(sr_r.value().color.a, 0.5f, 1e-5f);
            PROSCENIA_EXPECT(!sr_r.value().flip_x && sr_r.value().flip_y);
        }
    });

    proscenia::test::register_test("assets.database_mounts_unity3d_v17", [] {
        auto make_sf_v17 = [&](const std::vector<std::pair<int32_t, std::vector<uint8_t>>>& objs,
                               const std::string& ext_name) {
            std::vector<uint8_t> meta;
            push_cstr(meta, "2018.2.19f1");
            push_i32_le(meta, 5); // StandaloneWindows
            push_u8(meta, 0u);    // type_tree_enabled = false
            push_u32_le(meta, static_cast<uint32_t>(objs.size()));
            for (const auto& [cid, _] : objs) {
                push_i32_le(meta, cid);
                push_u8(meta, 0u);
                push_u16_le(meta, 0xFFFFu);
                if (cid == 114) push_zeros(meta, 16u);
                push_zeros(meta, 16u);
            }
            push_u32_le(meta, static_cast<uint32_t>(objs.size()));
            std::vector<uint8_t> data;
            for (size_t i = 0; i < objs.size(); ++i) {
                while ((meta.size() % 4u) != 0u) push_u8(meta, 0u);
                const uint32_t bstart = static_cast<uint32_t>(data.size());
                const uint32_t bsize = static_cast<uint32_t>(objs[i].second.size());
                data.insert(data.end(), objs[i].second.begin(), objs[i].second.end());
                push_u64_le(meta, static_cast<uint64_t>(i + 1)); // path_id
                push_u32_le(meta, bstart);
                push_u32_le(meta, bsize);
                push_i32_le(meta, static_cast<int32_t>(i));
            }
            push_u32_le(meta, 0u); // script types
            if (ext_name.empty()) {
                push_u32_le(meta, 0u);
            } else {
                push_u32_le(meta, 1u);
                push_cstr(meta, ext_name);
                push_zeros(meta, 16u);
                push_i32_le(meta, 0);
                push_cstr(meta, ext_name);
            }
            const uint32_t data_offset = static_cast<uint32_t>(20u + meta.size());
            const uint32_t total_size = data_offset + static_cast<uint32_t>(data.size());
            std::vector<uint8_t> file;
            push_u32_be(file, static_cast<uint32_t>(meta.size()));
            push_u32_be(file, total_size);
            push_u32_be(file, 17u); // format_version = 17
            push_u32_be(file, data_offset);
            push_u8(file, 0u); // little-endian
            push_zeros(file, 3u);
            file.insert(file.end(), meta.begin(), meta.end());
            file.insert(file.end(), data.begin(), data.end());
            return file;
        };

        auto lz4_literals = [](const std::vector<uint8_t>& raw) {
            std::vector<uint8_t> out;
            if (raw.size() < 15u) {
                out.push_back(static_cast<uint8_t>(raw.size() << 4u));
            } else {
                out.push_back(0xF0u);
                size_t rem = raw.size() - 15u;
                while (rem >= 255u) {
                    out.push_back(255u);
                    rem -= 255u;
                }
                out.push_back(static_cast<uint8_t>(rem));
            }
            out.insert(out.end(), raw.begin(), raw.end());
            return out;
        };

        std::vector<uint8_t> bs_payload;
        push_u32_le(bs_payload, 1u);
        push_aligned_str(bs_payload, "Assets/Scenes/main.unity");
        std::vector<uint8_t> rm_payload;
        push_u32_le(rm_payload, 1u);
        push_aligned_str(rm_payload, "ui/main");
        push_i32_le(rm_payload, 1);
        push_u64_le(rm_payload, 1u);
        const auto ggm = make_sf_v17({{141, bs_payload}, {147, rm_payload}}, "level0");

        std::vector<uint8_t> cam_payload;
        push_i32_le(cam_payload, 0);
        push_u64_le(cam_payload, 0u);
        push_u8(cam_payload, 1u);
        push_zeros(cam_payload, 3u);
        push_u32_le(cam_payload, 2u);
        push_zeros(cam_payload, 16u);
        push_zeros(cam_payload, 24u); // 2018.2 physical camera block
        push_f32_le(cam_payload, 0.0f);
        push_f32_le(cam_payload, 0.0f);
        push_f32_le(cam_payload, 1.0f);
        push_f32_le(cam_payload, 1.0f);
        push_f32_le(cam_payload, 0.3f);
        push_f32_le(cam_payload, 500.0f);
        push_f32_le(cam_payload, 60.0f);
        push_u8(cam_payload, 1u);
        push_zeros(cam_payload, 3u);
        push_f32_le(cam_payload, 360.0f);
        push_f32_le(cam_payload, 5.0f);
        push_u32_le(cam_payload, 0xFFu);
        const auto lvl0 = make_sf_v17({{20, cam_payload}}, "");

        const std::string ress_str = "PIXELDATA123";
        const std::vector<uint8_t> ress(ress_str.begin(), ress_str.end());
        const std::vector<uint8_t> builtin{'B', 'I', 'N', '!'};

        std::vector<uint8_t> uncomp;
        const uint64_t off_ggm = uncomp.size();
        uncomp.insert(uncomp.end(), ggm.begin(), ggm.end());
        const uint64_t off_lvl0 = uncomp.size();
        uncomp.insert(uncomp.end(), lvl0.begin(), lvl0.end());
        const uint64_t off_ress = uncomp.size();
        uncomp.insert(uncomp.end(), ress.begin(), ress.end());
        const uint64_t off_builtin = uncomp.size();
        uncomp.insert(uncomp.end(), builtin.begin(), builtin.end());

        // Split into 2 blocks: block 0 LZ4HC-tagged, block 1 uncompressed.
        const size_t split = uncomp.size() / 2u;
        const std::vector<uint8_t> blk0_raw(uncomp.begin(), uncomp.begin() + static_cast<ptrdiff_t>(split));
        const std::vector<uint8_t> blk0_comp = lz4_literals(blk0_raw);
        const std::vector<uint8_t> blk1_raw(uncomp.begin() + static_cast<ptrdiff_t>(split), uncomp.end());

        std::vector<uint8_t> info;
        push_zeros(info, 16u);
        push_u32_be(info, 2u); // 2 blocks
        push_u32_be(info, static_cast<uint32_t>(blk0_raw.size()));
        push_u32_be(info, static_cast<uint32_t>(blk0_comp.size()));
        info.push_back(0u);
        info.push_back(3u); // Lz4Hc
        push_u32_be(info, static_cast<uint32_t>(blk1_raw.size()));
        push_u32_be(info, static_cast<uint32_t>(blk1_raw.size()));
        info.push_back(0u);
        info.push_back(0u); // None
        push_u32_be(info, 4u); // 4 nodes
        push_u64_be(info, off_ggm);
        push_u64_be(info, ggm.size());
        push_u32_be(info, 4u);
        push_cstr(info, "globalgamemanagers");
        push_u64_be(info, off_lvl0);
        push_u64_be(info, lvl0.size());
        push_u32_be(info, 4u);
        push_cstr(info, "level0");
        push_u64_be(info, off_ress);
        push_u64_be(info, ress.size());
        push_u32_be(info, 0u);
        push_cstr(info, "sharedassets0.assets.resS");
        push_u64_be(info, off_builtin);
        push_u64_be(info, builtin.size());
        push_u32_be(info, 4u);
        push_cstr(info, "Resources/unity_builtin_extra");

        const auto info_comp = lz4_literals(info);
        std::vector<uint8_t> bundle;
        push_cstr(bundle, "UnityFS");
        push_u32_be(bundle, 6u);
        push_cstr(bundle, "5.x.x");
        push_cstr(bundle, "2018.2.19f1");
        const size_t total_pos = bundle.size();
        push_u64_be(bundle, 0u);
        push_u32_be(bundle, static_cast<uint32_t>(info_comp.size()));
        push_u32_be(bundle, static_cast<uint32_t>(info.size()));
        push_u32_be(bundle, 0x43u); // Lz4Hc (3) | combined (0x40)
        bundle.insert(bundle.end(), info_comp.begin(), info_comp.end());
        bundle.insert(bundle.end(), blk0_comp.begin(), blk0_comp.end());
        bundle.insert(bundle.end(), blk1_raw.begin(), blk1_raw.end());
        const uint64_t total_sz = bundle.size();
        for (int i = 0; i < 8; ++i) {
            bundle[total_pos + static_cast<size_t>(i)] =
                static_cast<uint8_t>((total_sz >> ((7 - i) * 8)) & 0xFFu);
        }

        const fs::path base = fs::temp_directory_path() / "proscenia_unity3d_db_test";
        std::error_code ec;
        fs::remove_all(base, ec);
        write_bytes(base / "UnityPlayer.dll", make_minimal_pe(0x014Cu));
        fs::create_directories(base / "Mono");
        write_bytes(base / "Demo_Data" / "Managed" / "Assembly-CSharp.dll", {0x4D, 0x5A});
        write_bytes(base / "Demo_Data" / "data.unity3d", bundle);

        auto probe_r = proscenia::probe_player_directory(base.string());
        PROSCENIA_EXPECT(probe_r.has_value());
        if (probe_r) {
            const auto& pr = probe_r.value();
            PROSCENIA_EXPECT(pr.support == proscenia::PlayerSupportStatus::SupportedTarget);
            PROSCENIA_EXPECT(pr.pointer_bits == 32u);
            PROSCENIA_EXPECT(pr.has_mono_dir && !pr.has_mono_bleeding_edge);
            PROSCENIA_EXPECT(pr.has_data_unity3d);
            PROSCENIA_EXPECT(pr.unity_version.raw == "2018.2.19f1");
            PROSCENIA_EXPECT(pr.serialized_asset_files.size() == 2u);
        }

        proscenia::AssetDatabase db((base / "Demo_Data").string());
        auto g_r = db.load_global_indices();
        PROSCENIA_EXPECT(g_r.has_value());
        PROSCENIA_EXPECT(db.build_scenes().size() == 1u &&
                      db.build_scenes()[0] == "Assets/Scenes/main.unity");
        PROSCENIA_EXPECT(db.resource_entry_count() == 1u);

        auto res_r = db.load_resource("ui/main");
        PROSCENIA_EXPECT(res_r.has_value());
        if (res_r) {
            const auto& ref = res_r.value();
            PROSCENIA_EXPECT(ref.file->full_path.find("data.unity3d::level0") != std::string::npos);
            PROSCENIA_EXPECT(ref.file->file.header.format_version == 17u);
            auto cam_r = proscenia::decode_camera(ref.payload, ref.file->file.unity_version, false);
            PROSCENIA_EXPECT(cam_r.has_value());
            if (cam_r) {
                PROSCENIA_EXPECT_NEAR(cam_r.value().orthographic_size, 360.0f, 1e-4f);
            }
        }

        auto builtin_r = db.load_file("Resources/unity_builtin_extra");
        PROSCENIA_EXPECT(!builtin_r.has_value() &&
                      builtin_r.error().code == proscenia::ErrorCode::Unsupported);

        auto slice_r = db.read_stream_slice("sharedassets0.assets.resS", 5u, 4u);
        PROSCENIA_EXPECT(slice_r.has_value());
        if (slice_r) {
            PROSCENIA_EXPECT(std::string(slice_r.value().begin(), slice_r.value().end()) == "DATA");
        }

        // Loose file on disk takes precedence over bundled node.
        write_bytes(base / "Demo_Data" / "sharedassets0.assets.resS", {'O', 'V', 'E', 'R'});
        auto over_r = db.read_stream_slice("sharedassets0.assets.resS", 0u, 4u);
        PROSCENIA_EXPECT(over_r.has_value());
        if (over_r) {
            PROSCENIA_EXPECT(std::string(over_r.value().begin(), over_r.value().end()) == "OVER");
        }

        fs::remove_all(base, ec);
    });

    proscenia::test::register_test("assets.decode_sprite_atlas", [] {
        // Synthetic Unity 6000.0 SpriteAtlas (includes atlasRectOffset + secondaryTextures).
        auto make_atlas = [](bool with_atlas_offset, bool with_secondary_textures) {
            std::vector<uint8_t> buf;
            push_aligned_str(buf, "LogoAtlas");
            // packed_sprites (1 PPtr)
            push_u32_le(buf, 1u);
            push_i32_le(buf, 0);
            push_u64_le(buf, 7001u);
            // packed_sprite_names (1 string)
            push_u32_le(buf, 1u);
            push_aligned_str(buf, "AcaciaLogo");
            // render_data_map (1 entry)
            push_u32_le(buf, 1u);
            for (uint8_t b = 0; b < 24u; ++b) push_u8(buf, static_cast<uint8_t>(0xA0u + b));
            // texture PPtr + alphaTexture PPtr
            push_i32_le(buf, 1);
            push_u64_le(buf, 9001u);
            push_i32_le(buf, 0);
            push_u64_le(buf, 0u);
            // textureRect (x, y, w, h)
            push_f32_le(buf, 16.0f);
            push_f32_le(buf, 32.0f);
            push_f32_le(buf, 256.0f);
            push_f32_le(buf, 128.0f);
            // textureRectOffset (Vec2)
            push_f32_le(buf, 2.0f);
            push_f32_le(buf, 4.0f);
            if (with_atlas_offset) {
                push_f32_le(buf, 8.0f);
                push_f32_le(buf, 12.0f);
            }
            // uvTransform (Vec4)
            push_f32_le(buf, 100.0f);
            push_f32_le(buf, 16.0f);
            push_f32_le(buf, 100.0f);
            push_f32_le(buf, 32.0f);
            // downscaleMultiplier + settingsRaw
            push_f32_le(buf, 1.0f);
            push_u32_le(buf, 3u);
            if (with_secondary_textures) {
                push_u32_le(buf, 1u); // 1 secondary texture
                push_i32_le(buf, 0);
                push_u64_le(buf, 9002u);
                push_aligned_str(buf, "_MaskTex");
            }
            // m_Tag + m_IsVariant
            push_aligned_str(buf, "UI_Splash");
            push_u8(buf, 1u);
            return buf;
        };

        const auto v6000 = proscenia::UnityVersion::parse("6000.0.45f1").value();
        const auto raw6 = make_atlas(true, true);
        auto r6 = proscenia::decode_sprite_atlas(raw6, v6000, false);
        PROSCENIA_EXPECT(r6.has_value());
        if (r6) {
            const auto& a = r6.value();
            PROSCENIA_EXPECT(a.name == "LogoAtlas");
            PROSCENIA_EXPECT(a.packed_sprites.size() == 1u && a.packed_sprites[0].path_id == 7001);
            PROSCENIA_EXPECT(a.packed_sprite_names.size() == 1u &&
                             a.packed_sprite_names[0] == "AcaciaLogo");
            PROSCENIA_EXPECT(a.render_data_map.size() == 1u);
            if (a.render_data_map.size() == 1u) {
                const auto& [key, data] = a.render_data_map[0];
                PROSCENIA_EXPECT(key[0] == 0xA0u && key[23] == 0xB7u);
                PROSCENIA_EXPECT(data.texture.file_id == 1 && data.texture.path_id == 9001);
                PROSCENIA_EXPECT_NEAR(data.texture_rect.x, 16.0f, 1e-5f);
                PROSCENIA_EXPECT_NEAR(data.texture_rect.width, 256.0f, 1e-5f);
                PROSCENIA_EXPECT_NEAR(data.atlas_rect_offset.x, 8.0f, 1e-5f);
                PROSCENIA_EXPECT_NEAR(data.atlas_rect_offset.y, 12.0f, 1e-5f);
                PROSCENIA_EXPECT(data.settings_raw == 3u);
            }
            PROSCENIA_EXPECT(a.tag == "UI_Splash");
            PROSCENIA_EXPECT(a.is_variant);
        }

        // Pre-2018.2 SpriteAtlas omits atlasRectOffset and secondaryTextures.
        const auto v2017 = proscenia::UnityVersion::parse("2017.4.40f1").value();
        const auto raw17 = make_atlas(false, false);
        auto r17 = proscenia::decode_sprite_atlas(raw17, v2017, false);
        PROSCENIA_EXPECT(r17.has_value());
        if (r17) {
            PROSCENIA_EXPECT(r17.value().render_data_map.size() == 1u);
            PROSCENIA_EXPECT_NEAR(r17.value().render_data_map[0].second.atlas_rect_offset.x, 0.0f,
                                  1e-5f);
            PROSCENIA_EXPECT(r17.value().tag == "UI_Splash");
            PROSCENIA_EXPECT(r17.value().is_variant);
        }

        // Truncated buffer fails cleanly.
        std::vector<uint8_t> trunc(raw6.begin(), raw6.begin() + 16);
        PROSCENIA_EXPECT(!proscenia::decode_sprite_atlas(trunc, v6000, false).has_value());
    });

    proscenia::test::register_test("assets.decode_tag_manager", [] {
        std::vector<uint8_t> buf;
        push_u32_le(buf, 2u);
        push_aligned_str(buf, "Dialogue");
        push_aligned_str(buf, "Transition");
        push_u32_le(buf, 8u);
        push_aligned_str(buf, "Default");
        push_aligned_str(buf, "TransparentFX");
        push_aligned_str(buf, "Ignore Raycast");
        push_aligned_str(buf, "");
        push_aligned_str(buf, "Water");
        push_aligned_str(buf, "UI");
        push_aligned_str(buf, "Naninovel 1");
        push_aligned_str(buf, "Naninovel 2");

        auto tm_r = proscenia::decode_tag_manager(buf, false);
        PROSCENIA_EXPECT(tm_r.has_value());
        if (tm_r) {
            PROSCENIA_EXPECT(tm_r.value().tags.size() == 2u);
            PROSCENIA_EXPECT(tm_r.value().tags[0] == "Dialogue" &&
                             tm_r.value().tags[1] == "Transition");
            PROSCENIA_EXPECT(tm_r.value().layers.size() == 8u);
            PROSCENIA_EXPECT(tm_r.value().layers[5] == "UI");
            PROSCENIA_EXPECT(tm_r.value().layers[6] == "Naninovel 1");
            PROSCENIA_EXPECT(tm_r.value().layers[7] == "Naninovel 2");
        }

        std::vector<uint8_t> bad(buf.begin(), buf.begin() + 10);
        PROSCENIA_EXPECT(!proscenia::decode_tag_manager(bad, false).has_value());
    });

    proscenia::test::register_test("assets.compressed_mip0_extract_and_bundle_unregister", [] {
        // 1. Direct BC1 (10), BC3 (12), BC7 (25) mip-0 extraction preserves bottom-up bytes and
        // trims trailing mip-chain bytes.
        std::vector<uint8_t> bc7_with_mips(16u + 16u, 0xA5u);
        bc7_with_mips[0] = 0x11u;
        bc7_with_mips[15] = 0x22u;
        auto r_bc7 = proscenia::extract_compressed_mip0_blocks(bc7_with_mips, 4u, 4u, 25);
        PROSCENIA_EXPECT(r_bc7.has_value());
        if (r_bc7) {
            PROSCENIA_EXPECT(r_bc7.value().unity_format == 25);
            PROSCENIA_EXPECT(r_bc7.value().blocks.size() == 16u);
            PROSCENIA_EXPECT(r_bc7.value().blocks[0] == 0x11u && r_bc7.value().blocks[15] == 0x22u);
        }

        std::vector<uint8_t> bc1_bytes(8u + 8u, 0x33u);
        auto r_bc1 = proscenia::extract_compressed_mip0_blocks(bc1_bytes, 4u, 4u, 10);
        PROSCENIA_EXPECT(r_bc1.has_value() && r_bc1.value().unity_format == 10 &&
                         r_bc1.value().blocks.size() == 8u);

        std::vector<uint8_t> bc3_bytes(16u, 0x44u);
        auto r_bc3 = proscenia::extract_compressed_mip0_blocks(bc3_bytes, 4u, 4u, 12);
        PROSCENIA_EXPECT(r_bc3.has_value() && r_bc3.value().unity_format == 12 &&
                         r_bc3.value().blocks.size() == 16u);

        // Truncated BC7 fails; non-BCn RGBA32 returns Unsupported.
        std::vector<uint8_t> short_bc7(8u, 0u);
        PROSCENIA_EXPECT(!proscenia::extract_compressed_mip0_blocks(short_bc7, 4u, 4u, 25).has_value());
        std::vector<uint8_t> rgba32(64u, 0xFFu);
        auto r_rgba = proscenia::extract_compressed_mip0_blocks(rgba32, 4u, 4u, 4);
        PROSCENIA_EXPECT(!r_rgba.has_value() &&
                         r_rgba.error().code == proscenia::ErrorCode::Unsupported);

        // 2. AssetDatabase::extract_texture_mip0 clamps non-Crunch stream reads to mip-0 size.
        const fs::path tmp_dir = fs::temp_directory_path() / "proscenia_mip0_clamp_test";
        std::error_code ec;
        fs::create_directories(tmp_dir, ec);
        const fs::path ress_path = tmp_dir / "tex_test.resS";
        std::vector<uint8_t> stream_blob(128u, 0xEEu); // 8x8 BC7 mip0 = 64B + 64B mip1..N
        for (size_t i = 0; i < 64u; ++i) stream_blob[i] = static_cast<uint8_t>(i);
        write_bytes(ress_path, stream_blob);

        proscenia::AssetDatabase db(tmp_dir.string());
        proscenia::LoadedSerializedFile owner{};
        owner.key = "tex_test";
        proscenia::Texture2DMeta meta{};
        meta.name = "CharAtlas8x8";
        meta.width = 8;
        meta.height = 8;
        meta.texture_format = 25; // BC7
        meta.mip_count = 4;
        meta.stream_data.path = "tex_test.resS";
        meta.stream_data.offset = 0u;
        meta.stream_data.size = 128u; // includes mip 1..3

        auto mip0_r = db.extract_texture_mip0(owner, meta);
        PROSCENIA_EXPECT(mip0_r.has_value());
        if (mip0_r) {
            PROSCENIA_EXPECT(mip0_r.value().blocks.size() == 64u);
            PROSCENIA_EXPECT(mip0_r.value().blocks[0] == 0u && mip0_r.value().blocks[63] == 63u);
        }

        // 3. AssetDatabase::register_bundle_file + unregister_bundle_file releases the entry.
        proscenia::AssetBundleDirectory dummy_dir{};
        proscenia::AssetBundleNodeInfo node{};
        node.path = "cab-test-bundle";
        dummy_dir.nodes.push_back(node);
        proscenia::SerializedFile dummy_sf{};
        std::vector<uint8_t> raw_sf(1024u, 0x5Au);
        auto reg_r = db.register_bundle_file("cab-test-bundle", "/virtual/test.bundle",
                                             std::move(dummy_dir), std::move(raw_sf),
                                             std::move(dummy_sf));
        PROSCENIA_EXPECT(reg_r.has_value());
        PROSCENIA_EXPECT(db.load_file("cab-test-bundle").has_value());
        PROSCENIA_EXPECT(db.unregister_bundle_file("cab-test-bundle"));
        PROSCENIA_EXPECT(!db.unregister_bundle_file("cab-test-bundle"));
        PROSCENIA_EXPECT(!db.load_file("cab-test-bundle").has_value());

        fs::remove_all(tmp_dir, ec);
    });

    proscenia::test::register_test("assets.decode_sprite_renderer_mask_and_material_props", [] {
        auto push_f32_le = [](std::vector<uint8_t>& buf, float v) {
            uint32_t u = 0;
            std::memcpy(&u, &v, sizeof(u));
            push_u32_le(buf, u);
        };
        auto push_pptr_le = [](std::vector<uint8_t>& buf, int32_t fid, int64_t pid) {
            push_u32_le(buf, static_cast<uint32_t>(fid));
            push_u64_le(buf, static_cast<uint64_t>(pid));
        };
        const proscenia::UnityVersion v6000{6000, 0, 48, 'f', 1, "6000.0.48f1"};

        // 1. SpriteRenderer (Unity 6000) with 1 material, Sliced drawMode=1, and size=(6.91, 29.95).
        {
            std::vector<uint8_t> buf;
            push_pptr_le(buf, 0, 1001); // m_GameObject
            buf.push_back(1u);          // m_Enabled
            push_zeros(buf, 12u);       // Unity 6000 Renderer u8 flags
            while ((buf.size() & 3u) != 0u) buf.push_back(0u);
            push_zeros(buf, 8u);        // m_RenderingLayerMask + m_RendererPriority
            push_zeros(buf, 36u);       // lightmap indices + tiling/offset
            push_u32_le(buf, 1u);       // m_Materials.size = 1
            push_pptr_le(buf, 2, 555);  // m_Materials[0]
            push_zeros(buf, 40u);       // staticBatchInfo + root + probeAnchor + volumeOverride
            push_u32_le(buf, 7u);       // m_SortingLayerID
            buf.push_back(0u); buf.push_back(0u); // m_SortingLayer
            buf.push_back(12u); buf.push_back(0u); // m_SortingOrder = 12
            push_pptr_le(buf, 0, 2002); // m_Sprite
            push_f32_le(buf, 0.25f); push_f32_le(buf, 0.5f);
            push_f32_le(buf, 0.75f); push_f32_le(buf, 1.0f); // m_Color
            buf.push_back(1u);          // m_FlipX
            buf.push_back(0u);          // m_FlipY
            while ((buf.size() & 3u) != 0u) buf.push_back(0u);
            push_u32_le(buf, 1u);       // m_DrawMode = Sliced (1)
            push_f32_le(buf, 6.91f);
            push_f32_le(buf, 29.95f);

            auto r = proscenia::decode_sprite_renderer(buf, v6000, false);
            PROSCENIA_EXPECT(r.has_value());
            if (r) {
                PROSCENIA_EXPECT(r.value().game_object.path_id == 1001);
                PROSCENIA_EXPECT(r.value().enabled);
                PROSCENIA_EXPECT(r.value().sorting_layer_id == 7);
                PROSCENIA_EXPECT(r.value().sorting_order == 12);
                PROSCENIA_EXPECT(r.value().sprite.path_id == 2002);
                PROSCENIA_EXPECT(r.value().flip_x && !r.value().flip_y);
                PROSCENIA_EXPECT(r.value().draw_mode == 1);
                PROSCENIA_EXPECT_NEAR(r.value().size.x, 6.91f, 1e-4f);
                PROSCENIA_EXPECT_NEAR(r.value().size.y, 29.95f, 1e-4f);
                PROSCENIA_EXPECT(r.value().materials.size() == 1u &&
                                 r.value().materials[0].file_id == 2 &&
                                 r.value().materials[0].path_id == 555);
            }
        }

        // 2. SpriteMask (class_id 331, Unity 6000).
        {
            std::vector<uint8_t> buf;
            push_pptr_le(buf, 0, 3003); // m_GameObject
            buf.push_back(1u);          // m_Enabled
            push_zeros(buf, 12u);       // Unity 6000 u8 flags
            while ((buf.size() & 3u) != 0u) buf.push_back(0u);
            push_zeros(buf, 8u + 36u);  // mask/priority + lightmap
            push_u32_le(buf, 0u);       // m_Materials.size = 0
            push_zeros(buf, 40u + 8u);  // batch/probe + sorting
            push_pptr_le(buf, 0, 4004); // m_Sprite
            push_f32_le(buf, 0.25f);    // m_MaskAlphaCutoff
            push_u32_le(buf, 11u);      // m_FrontSortingLayerID
            push_u32_le(buf, 22u);      // m_BackSortingLayerID
            push_zeros(buf, 4u);        // front/back sorting layer i16
            buf.push_back(5u); buf.push_back(0u);  // m_FrontSortingOrder = 5
            buf.push_back(2u); buf.push_back(0u);  // m_BackSortingOrder = 2
            buf.push_back(1u);          // m_IsCustomRangeActive

            auto r = proscenia::decode_sprite_mask(buf, v6000, false);
            PROSCENIA_EXPECT(r.has_value());
            if (r) {
                PROSCENIA_EXPECT(r.value().game_object.path_id == 3003);
                PROSCENIA_EXPECT(r.value().enabled);
                PROSCENIA_EXPECT(r.value().sprite.path_id == 4004);
                PROSCENIA_EXPECT_NEAR(r.value().alpha_cutoff, 0.25f, 1e-4f);
                PROSCENIA_EXPECT(r.value().front_sorting_layer_id == 11);
                PROSCENIA_EXPECT(r.value().back_sorting_layer_id == 22);
                PROSCENIA_EXPECT(r.value().front_sorting_order == 5);
                PROSCENIA_EXPECT(r.value().back_sorting_order == 2);
                PROSCENIA_EXPECT(r.value().is_custom_range_active);
            }
        }

        // 3. Material m_SavedProperties (m_CustomRenderQueue + m_Ints + m_Floats + m_Colors).
        {
            std::vector<uint8_t> buf;
            push_aligned_str(buf, "MaskableTransparent");
            push_pptr_le(buf, 0, 77); // m_Shader
            push_u32_le(buf, 0u);     // invalidKeywords
            push_u32_le(buf, 0u);     // validKeywords
            push_u32_le(buf, 4u);     // m_LightmapFlags
            buf.push_back(0u);        // m_EnableInstancingVariants
            buf.push_back(0u);        // m_DoubleSidedGI
            while ((buf.size() & 3u) != 0u) buf.push_back(0u);
            push_u32_le(buf, 3000u);  // m_CustomRenderQueue
            push_u32_le(buf, 0u);     // stringTagMap
            push_u32_le(buf, 0u);     // disabledShaderPasses
            push_u32_le(buf, 0u);     // m_TexEnvs
            push_u32_le(buf, 1u);     // m_Ints
            push_aligned_str(buf, "_Stencil");
            push_u32_le(buf, 1u);
            push_u32_le(buf, 1u);     // m_Floats
            push_aligned_str(buf, "_StencilComp");
            push_f32_le(buf, 3.0f);
            push_u32_le(buf, 1u);     // m_Colors
            push_aligned_str(buf, "_Color");
            push_f32_le(buf, 1.0f); push_f32_le(buf, 0.5f);
            push_f32_le(buf, 0.25f); push_f32_le(buf, 0.75f);

            auto r = proscenia::decode_material(buf, v6000, false);
            PROSCENIA_EXPECT(r.has_value());
            if (r) {
                PROSCENIA_EXPECT(r.value().custom_render_queue == 3000);
                PROSCENIA_EXPECT(r.value().ints.size() == 1u &&
                                 r.value().ints[0].first == "_Stencil" &&
                                 r.value().ints[0].second == 1);
                PROSCENIA_EXPECT(r.value().floats.size() == 1u &&
                                 r.value().floats[0].first == "_StencilComp");
                PROSCENIA_EXPECT_NEAR(r.value().floats[0].second, 3.0f, 1e-4f);
                PROSCENIA_EXPECT(r.value().colors.size() == 1u &&
                                 r.value().colors[0].first == "_Color");
                PROSCENIA_EXPECT_NEAR(r.value().colors[0].second.g, 0.5f, 1e-4f);
            }
        }
    });

    proscenia::test::register_test("assets.sprite_renderer_and_mask_unity_2019_4_tier", [] {
        auto push_f32_le = [](std::vector<uint8_t>& buf, float v) {
            uint32_t u = 0;
            std::memcpy(&u, &v, sizeof(u));
            push_u32_le(buf, u);
        };
        auto push_pptr_le = [](std::vector<uint8_t>& buf, int32_t fid, int64_t pid) {
            push_u32_le(buf, static_cast<uint32_t>(fid));
            push_u64_le(buf, static_cast<uint64_t>(pid));
        };
        auto build_sr = [&](size_t u8_flags, size_t mask_prio_bytes) {
            std::vector<uint8_t> buf;
            push_pptr_le(buf, 0, 701); // m_GameObject
            buf.push_back(1u);         // m_Enabled
            push_zeros(buf, u8_flags);
            while ((buf.size() & 3u) != 0u) buf.push_back(0u);
            push_zeros(buf, mask_prio_bytes);
            push_zeros(buf, 36u);      // lightmap indices + 2 Vec4
            push_u32_le(buf, 1u);      // 1 material
            push_pptr_le(buf, 1, 888); // m_Materials[0]
            push_zeros(buf, 40u);      // static batch + probe anchor + light probe override
            push_u32_le(buf, 9u);      // m_SortingLayerID
            buf.push_back(0u); buf.push_back(0u); // m_SortingLayer
            buf.push_back(0x0Bu); buf.push_back(0x00u); // m_SortingOrder = 11
            push_pptr_le(buf, 0, 909); // m_Sprite
            push_f32_le(buf, 0.2f); push_f32_le(buf, 0.4f);
            push_f32_le(buf, 0.6f); push_f32_le(buf, 0.8f); // m_Color
            buf.push_back(0u);         // m_FlipX
            buf.push_back(1u);         // m_FlipY
            while ((buf.size() & 3u) != 0u) buf.push_back(0u);
            push_u32_le(buf, 2u);      // m_DrawMode = Tiled
            push_f32_le(buf, 3.5f);
            push_f32_le(buf, 4.25f);
            return buf;
        };
        auto build_sm = [&](size_t u8_flags, size_t mask_prio_bytes) {
            std::vector<uint8_t> buf;
            push_pptr_le(buf, 0, 702); // m_GameObject
            buf.push_back(1u);         // m_Enabled
            push_zeros(buf, u8_flags);
            while ((buf.size() & 3u) != 0u) buf.push_back(0u);
            push_zeros(buf, mask_prio_bytes + 36u);
            push_u32_le(buf, 0u);      // 0 materials
            push_zeros(buf, 40u + 8u); // batch/probe + sorting
            push_pptr_le(buf, 0, 910); // m_Sprite
            push_f32_le(buf, 0.35f);   // m_MaskAlphaCutoff
            push_u32_le(buf, 3u);      // m_FrontSortingLayerID
            push_u32_le(buf, 4u);      // m_BackSortingLayerID
            push_zeros(buf, 4u);
            buf.push_back(7u); buf.push_back(0u); // m_FrontSortingOrder = 7
            buf.push_back(1u); buf.push_back(0u); // m_BackSortingOrder = 1
            buf.push_back(1u);         // m_IsCustomRangeActive
            return buf;
        };

        // Unity 2019.4 (7 u8 flags -> align4 = 20, + 8B mask/priority = 28).
        const auto v2019_4 = proscenia::UnityVersion::parse("2019.4.40f1").value();
        auto sr19 = proscenia::decode_sprite_renderer(build_sr(7u, 8u), v2019_4, false);
        PROSCENIA_EXPECT(sr19.has_value());
        if (sr19) {
            PROSCENIA_EXPECT(sr19.value().game_object.path_id == 701);
            PROSCENIA_EXPECT(sr19.value().sorting_layer_id == 9);
            PROSCENIA_EXPECT(sr19.value().sorting_order == 11);
            PROSCENIA_EXPECT(sr19.value().sprite.path_id == 909);
            PROSCENIA_EXPECT(!sr19.value().flip_x && sr19.value().flip_y);
            PROSCENIA_EXPECT(sr19.value().draw_mode == 2);
            PROSCENIA_EXPECT_NEAR(sr19.value().size.x, 3.5f, 1e-4f);
            PROSCENIA_EXPECT_NEAR(sr19.value().size.y, 4.25f, 1e-4f);
            PROSCENIA_EXPECT(sr19.value().materials.size() == 1u &&
                             sr19.value().materials[0].path_id == 888);
        }
        auto sm19 = proscenia::decode_sprite_mask(build_sm(7u, 8u), v2019_4, false);
        PROSCENIA_EXPECT(sm19.has_value());
        if (sm19) {
            PROSCENIA_EXPECT(sm19.value().game_object.path_id == 702);
            PROSCENIA_EXPECT(sm19.value().sprite.path_id == 910);
            PROSCENIA_EXPECT_NEAR(sm19.value().alpha_cutoff, 0.35f, 1e-4f);
            PROSCENIA_EXPECT(sm19.value().front_sorting_layer_id == 3);
            PROSCENIA_EXPECT(sm19.value().back_sorting_layer_id == 4);
            PROSCENIA_EXPECT(sm19.value().front_sorting_order == 7);
            PROSCENIA_EXPECT(sm19.value().back_sorting_order == 1);
            PROSCENIA_EXPECT(sm19.value().is_custom_range_active);
        }

        // Unity 2018.3..2019.2 (6 u8 flags -> align4 = 20, + 8B mask/priority = 28).
        const auto v2018_4 = proscenia::UnityVersion::parse("2018.4.36f1").value();
        auto sr18_4 = proscenia::decode_sprite_renderer(build_sr(6u, 8u), v2018_4, false);
        PROSCENIA_EXPECT(sr18_4.has_value());
        if (sr18_4) {
            PROSCENIA_EXPECT(sr18_4.value().sprite.path_id == 909);
            PROSCENIA_EXPECT(sr18_4.value().sorting_order == 11);
        }

        // Unity 2020.1..2021.1 (8 u8 flags -> align4 = 24, + 8B mask/priority = 32).
        const auto v2020_3 = proscenia::UnityVersion::parse("2020.3.48f1").value();
        auto sr20 = proscenia::decode_sprite_renderer(build_sr(8u, 8u), v2020_3, false);
        PROSCENIA_EXPECT(sr20.has_value());
        if (sr20) {
            PROSCENIA_EXPECT(sr20.value().sprite.path_id == 909);
            PROSCENIA_EXPECT(sr20.value().sorting_order == 11);
        }
    });

    proscenia::test::register_test("assets.texture_max_dim_mip_and_downsample", [] {
        proscenia::AssetDatabase db(".");
        proscenia::LoadedSerializedFile dummy_owner{};
        dummy_owner.key = "synthetic";

        // 1. Inline BC7 (fmt=25) 16x8 with 2 mips: mip0=4x2 blocks (128B), mip1=2x1 blocks (32B).
        std::vector<uint8_t> bc7_payload(128u + 32u, 0x11u);
        for (size_t i = 128u; i < bc7_payload.size(); ++i) bc7_payload[i] = 0xA5u;
        proscenia::Texture2DMeta bc7_meta{};
        bc7_meta.name = "OversizedBc7";
        bc7_meta.width = 16;
        bc7_meta.height = 8;
        bc7_meta.texture_format = 25;
        bc7_meta.mip_count = 2;
        bc7_meta.image_data_offset = 0u;
        bc7_meta.image_data_size = static_cast<uint32_t>(bc7_payload.size());

        // No max_dim cap -> returns full mip0 (16x8, 128 bytes of 0x11).
        auto full_r = db.extract_texture_mip0(dummy_owner, bc7_meta, bc7_payload, 0u);
        PROSCENIA_EXPECT(full_r.has_value());
        if (full_r) {
            PROSCENIA_EXPECT(full_r.value().width == 16u && full_r.value().height == 8u);
            PROSCENIA_EXPECT(full_r.value().blocks.size() == 128u);
            PROSCENIA_EXPECT(full_r.value().blocks[0] == 0x11u);
        }

        // max_dim=8 -> selects mip1 (8x4, 32 bytes of 0xA5).
        auto mip1_r = db.extract_texture_mip0(dummy_owner, bc7_meta, bc7_payload, 8u);
        PROSCENIA_EXPECT(mip1_r.has_value());
        if (mip1_r) {
            PROSCENIA_EXPECT(mip1_r.value().width == 8u && mip1_r.value().height == 4u);
            PROSCENIA_EXPECT(mip1_r.value().blocks.size() == 32u);
            PROSCENIA_EXPECT(mip1_r.value().blocks[0] == 0xA5u);
        }

        // With mip_count=1 and max_dim=8 -> cannot satisfy compressed mip, returns Unsupported so
        // caller falls back to RGBA8 downsample.
        bc7_meta.mip_count = 1;
        auto no_mip_r = db.extract_texture_mip0(dummy_owner, bc7_meta, bc7_payload, 8u);
        PROSCENIA_EXPECT(!no_mip_r.has_value());

        // 2. Inline RGBA32 (fmt=4) 8x4 with mip_count=1 and max_dim=4 -> 2x box-downsampled to 4x2.
        std::vector<uint8_t> rgba_payload(8u * 4u * 4u, 0u);
        for (size_t i = 0; i < 8u * 4u; ++i) {
            rgba_payload[i * 4u + 0u] = 40u;
            rgba_payload[i * 4u + 1u] = 120u;
            rgba_payload[i * 4u + 2u] = 200u;
            rgba_payload[i * 4u + 3u] = 255u;
        }
        proscenia::Texture2DMeta rgba_meta{};
        rgba_meta.name = "OversizedRgba";
        rgba_meta.width = 8;
        rgba_meta.height = 4;
        rgba_meta.texture_format = 4;
        rgba_meta.mip_count = 1;
        rgba_meta.image_data_offset = 0u;
        rgba_meta.image_data_size = static_cast<uint32_t>(rgba_payload.size());
        auto ds_r = db.decode_texture_rgba8(dummy_owner, rgba_meta, rgba_payload, 4u);
        PROSCENIA_EXPECT(ds_r.has_value());
        if (ds_r) {
            PROSCENIA_EXPECT(ds_r.value().width == 4u && ds_r.value().height == 2u);
            PROSCENIA_EXPECT(ds_r.value().pixels.size() == 4u * 2u * 4u);
            PROSCENIA_EXPECT(ds_r.value().pixels[0] == 40u && ds_r.value().pixels[1] == 120u &&
                             ds_r.value().pixels[2] == 200u && ds_r.value().pixels[3] == 255u);
        }
    });

    proscenia::test::register_test("assets.decode_mesh_renderer_and_mesh_geometry", [] {
        auto push_f32_le = [](std::vector<uint8_t>& b, float v) {
            uint32_t u = 0;
            std::memcpy(&u, &v, 4u);
            push_u32_le(b, u);
        };
        auto push_pptr_le = [](std::vector<uint8_t>& b, int32_t fid, int64_t pid) {
            push_i32_le(b, fid);
            push_u64_le(b, static_cast<uint64_t>(pid));
        };
        const auto v6000 = proscenia::UnityVersion::parse("6000.0.48f1").value();

        // 1. MeshRenderer (class_id 23) with Unity 6000.0 Renderer header (12 u8 flags + 8B mask/prio).
        std::vector<uint8_t> mr_buf;
        push_pptr_le(mr_buf, 0, 501); // m_GameObject
        mr_buf.push_back(1u);         // m_Enabled
        push_zeros(mr_buf, 12u);      // Renderer u8 flags
        while ((mr_buf.size() & 3u) != 0u) mr_buf.push_back(0u);
        push_zeros(mr_buf, 8u + 36u); // renderingLayerMask/priority + lightmap
        push_u32_le(mr_buf, 1u);      // 1 material
        push_pptr_le(mr_buf, 0, 777);
        push_zeros(mr_buf, 40u);      // static batch + probes
        push_i32_le(mr_buf, 3);       // m_SortingLayerID
        mr_buf.push_back(0u); mr_buf.push_back(0u); // m_SortingLayer
        mr_buf.push_back(5u); mr_buf.push_back(0u); // m_SortingOrder = 5

        auto mr_r = proscenia::decode_mesh_renderer(mr_buf, v6000, false);
        PROSCENIA_EXPECT(mr_r.has_value());
        if (mr_r) {
            PROSCENIA_EXPECT(mr_r.value().game_object.path_id == 501);
            PROSCENIA_EXPECT(mr_r.value().enabled);
            PROSCENIA_EXPECT(mr_r.value().materials.size() == 1u &&
                             mr_r.value().materials[0].path_id == 777);
            PROSCENIA_EXPECT(mr_r.value().sorting_layer_id == 3 &&
                             mr_r.value().sorting_order == 5);
        }

        // 2. Mesh (class_id 43) with 3 vertices (pos float3 + uv0 float2), 1 triangle (UInt16).
        std::vector<uint8_t> m_buf;
        push_aligned_str(m_buf, "CourtFloor");
        push_u32_le(m_buf, 1u); // 1 submesh
        push_u32_le(m_buf, 0u); // firstByte
        push_u32_le(m_buf, 3u); // indexCount
        push_i32_le(m_buf, 0);  // topology = Triangles
        push_u32_le(m_buf, 0u); // baseVertex
        push_u32_le(m_buf, 0u); // firstVertex
        push_u32_le(m_buf, 3u); // vertexCount
        push_zeros(m_buf, 24u); // localAABB
        // m_Shapes (4 empty vectors), m_BindPose, m_BoneNameHashes, m_RootBoneNameHash,
        // m_BonesAABB, m_VariableBoneCountWeights (all 0 for Unity 2019.1+).
        for (int k = 0; k < 9; ++k) push_u32_le(m_buf, 0u);
        // flags (4B), m_IndexFormat=0 (UInt16), m_IndexBuffer (6B -> align 4 = 8B).
        push_zeros(m_buf, 4u);
        push_i32_le(m_buf, 0);
        push_u32_le(m_buf, 6u);
        const uint16_t idx[3]{0u, 1u, 2u};
        for (uint16_t iv : idx) {
            m_buf.push_back(static_cast<uint8_t>(iv & 0xFFu));
            m_buf.push_back(static_cast<uint8_t>(iv >> 8u));
        }
        while ((m_buf.size() & 3u) != 0u) m_buf.push_back(0u);
        // m_VertexData: vertexCount=3, 5 channels (ch0=pos float3@0, ch4=uv0 float2@12).
        push_u32_le(m_buf, 3u);
        push_u32_le(m_buf, 5u);
        const uint8_t chs[5][4]{
            {0, 0, 0, 3},  // ch0: pos Float32x3 @ 0
            {0, 0, 0, 0},  // ch1: normal unused
            {0, 0, 0, 0},  // ch2: tangent unused
            {0, 0, 0, 0},  // ch3: color unused
            {0, 12, 0, 2}, // ch4: uv0 Float32x2 @ 12
        };
        for (const auto& ch : chs) m_buf.insert(m_buf.end(), ch, ch + 4);
        push_u32_le(m_buf, 3u * 20u); // 3 verts * 20 bytes
        const float vdata[3][5]{
            {-1.0f, 0.0f, 2.0f, 0.0f, 0.0f},
            { 1.0f, 0.0f, 2.0f, 1.0f, 0.0f},
            { 0.0f, 2.0f, 2.0f, 0.5f, 1.0f},
        };
        for (const auto& v : vdata) {
            for (float f : v) push_f32_le(m_buf, f);
        }

        auto m_r = proscenia::decode_mesh(m_buf, v6000, false);
        PROSCENIA_EXPECT(m_r.has_value());
        if (m_r) {
            std::vector<proscenia::Vec3> pos;
            std::vector<proscenia::Vec2> uvs;
            std::vector<proscenia::Color> cols;
            std::vector<uint32_t> indices;
            proscenia::unpack_mesh_asset_geometry(
                m_r.value(), m_r.value().inline_vertex_data, v6000, pos, uvs, cols, indices);
            PROSCENIA_EXPECT(pos.size() == 3u && uvs.size() == 3u && indices.size() == 3u);
            if (pos.size() == 3u && uvs.size() == 3u) {
                PROSCENIA_EXPECT_NEAR(pos[2].y, 2.0f, 1e-5f);
                PROSCENIA_EXPECT_NEAR(pos[2].z, 2.0f, 1e-5f);
                PROSCENIA_EXPECT_NEAR(uvs[2].x, 0.5f, 1e-5f);
                PROSCENIA_EXPECT_NEAR(uvs[2].y, 1.0f, 1e-5f);
            }
        }
    });

    proscenia::test::register_test("assets.stream_texture_mip0_strips_chunks_and_validates", [] {
        // Synthetic 8x16 BC7 texture (2x4 blocks = 8 blocks * 16B = 128B) stored in a temp .resS.
        const std::filesystem::path tmp_dir =
            std::filesystem::temp_directory_path() / "proscenia_test_stream_strips";
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
        std::filesystem::create_directories(tmp_dir, ec);
        const std::filesystem::path ress_path = tmp_dir / "tex.resS";
        std::vector<uint8_t> expected(128u);
        for (size_t i = 0; i < expected.size(); ++i) expected[i] = static_cast<uint8_t>(i);
        {
            std::ofstream ofs(ress_path, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(expected.data()),
                      static_cast<std::streamsize>(expected.size()));
        }

        proscenia::AssetDatabase assets(tmp_dir.string());
        proscenia::LoadedSerializedFile owner{};
        owner.key = "cab-stream";

        proscenia::Texture2DMeta meta{};
        meta.name = "SyntheticBC7";
        meta.width = 8;
        meta.height = 16;
        meta.mip_count = 1;
        meta.texture_format = 25; // BC7
        meta.stream_data.path = ress_path.string();
        meta.stream_data.offset = 0u;
        meta.stream_data.size = static_cast<uint32_t>(expected.size());

        // Block row = (8/4)*16 = 32B. Capping chunk at 64B yields 2 strips of 8 pixel rows each.
        bool began = false;
        uint32_t begin_w = 0u, begin_h = 0u;
        int32_t begin_fmt = 0;
        size_t begin_total = 0u;
        std::vector<uint8_t> reassembled(expected.size(), 0u);
        std::vector<std::pair<uint32_t, uint32_t>> strips;
        const bool ok = assets.stream_texture_mip0_strips(
            owner, meta, /*max_dim=*/0u, /*max_chunk_bytes=*/64u,
            [&](uint32_t w, uint32_t h, int32_t fmt, size_t total) {
                began = true;
                begin_w = w;
                begin_h = h;
                begin_fmt = fmt;
                begin_total = total;
                return true;
            },
            [&](uint32_t y_off, uint32_t h_rows, std::span<const uint8_t> data) {
                strips.emplace_back(y_off, h_rows);
                const size_t byte_off = (static_cast<size_t>(y_off) / 4u) * 32u;
                std::memcpy(reassembled.data() + byte_off, data.data(), data.size());
                return true;
            });
        PROSCENIA_EXPECT(ok && began);
        PROSCENIA_EXPECT(begin_w == 8u && begin_h == 16u && begin_fmt == 25 &&
                         begin_total == expected.size());
        PROSCENIA_EXPECT(strips.size() == 2u);
        PROSCENIA_EXPECT(strips[0].first == 0u && strips[0].second == 8u);
        PROSCENIA_EXPECT(strips[1].first == 8u && strips[1].second == 8u);
        PROSCENIA_EXPECT(reassembled == expected);

        // Reject when max_chunk_bytes < single block row (32B) or unsupported format (RGBA32=4).
        bool bad_called = false;
        const bool too_small = assets.stream_texture_mip0_strips(
            owner, meta, 0u, 16u,
            [&](uint32_t, uint32_t, int32_t, size_t) {
                bad_called = true;
                return true;
            },
            [](uint32_t, uint32_t, std::span<const uint8_t>) { return true; });
        PROSCENIA_EXPECT(!too_small && !bad_called);

        proscenia::Texture2DMeta rgba_meta = meta;
        rgba_meta.texture_format = 4; // RGBA32
        const bool wrong_fmt = assets.stream_texture_mip0_strips(
            owner, rgba_meta, 0u, 64u,
            [&](uint32_t, uint32_t, int32_t, size_t) {
                bad_called = true;
                return true;
            },
            [](uint32_t, uint32_t, std::span<const uint8_t>) { return true; });
        PROSCENIA_EXPECT(!wrong_fmt && !bad_called);

        std::filesystem::remove_all(tmp_dir, ec);
    });

    proscenia::test::register_test("assets.decode_build_settings", [] {
        std::vector<uint8_t> buf;
        push_u32_le(buf, 3u);
        push_aligned_str(buf, "Assets/Scenes/Main_Menu.unity");
        push_aligned_str(buf, "Assets/Scenes/NodeMap.unity");
        push_aligned_str(buf, "Assets/Scenes/Loading.unity");
        auto bs = proscenia::decode_build_settings(buf, false);
        PROSCENIA_EXPECT(bs.has_value());
        if (bs) {
            PROSCENIA_EXPECT(bs.value().scenes.size() == 3u);
            PROSCENIA_EXPECT(bs.value().scenes[0] == "Assets/Scenes/Main_Menu.unity");
            PROSCENIA_EXPECT(bs.value().scenes[1] == "Assets/Scenes/NodeMap.unity");
            PROSCENIA_EXPECT(bs.value().scenes[2] == "Assets/Scenes/Loading.unity");
        }
    });

    proscenia::test::register_test("assets.video_clip_and_player_decoders", [] {
        auto push_u16_le = [](std::vector<uint8_t>& out, uint16_t v) {
            out.push_back(static_cast<uint8_t>(v & 0xFFu));
            out.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
        };
        auto push_u64_le = [](std::vector<uint8_t>& out, uint64_t v) {
            for (int i = 0; i < 8; ++i) {
                out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
            }
        };
        auto push_f32_le = [&](std::vector<uint8_t>& out, float v) {
            uint32_t bits = 0;
            std::memcpy(&bits, &v, sizeof(bits));
            push_u32_le(out, bits);
        };
        auto push_f64_le = [&](std::vector<uint8_t>& out, double v) {
            uint64_t bits = 0;
            std::memcpy(&bits, &v, sizeof(bits));
            push_u64_le(out, bits);
        };
        auto push_align4 = [](std::vector<uint8_t>& out) {
            while ((out.size() & 3u) != 0u) out.push_back(0u);
        };
        auto push_pptr_le = [&](std::vector<uint8_t>& out, int32_t fid, int64_t pid) {
            push_u32_le(out, static_cast<uint32_t>(fid));
            push_u64_le(out, static_cast<uint64_t>(pid));
        };

        // 1) Unity 2018.2 VideoClip (no m_VideoShaders / m_sRGB)
        {
            std::vector<uint8_t> buf;
            push_aligned_str(buf, "intro_op");
            push_aligned_str(buf, "Assets/video/intro_op.mp4");
            push_u32_le(buf, 1280u);
            push_u32_le(buf, 720u);
            push_u32_le(buf, 1280u);
            push_u32_le(buf, 720u);
            push_u32_le(buf, 1u);
            push_u32_le(buf, 1u);
            push_f64_le(buf, 30.0);
            push_u64_le(buf, 300u);
            push_u32_le(buf, 0u);
            push_u32_le(buf, 1u);
            push_u16_le(buf, 2u);
            push_align4(buf);
            push_u32_le(buf, 1u);
            push_u32_le(buf, 48000u);
            push_u32_le(buf, 1u);
            push_aligned_str(buf, "en");
            push_aligned_str(buf, "archive:/CAB-test/CAB-test.resource");
            push_u64_le(buf, 128u);
            push_u64_le(buf, 4096u);
            buf.push_back(0u); // m_HasSplitAlpha

            auto ver = proscenia::UnityVersion::parse("2018.2.19f1").value();
            auto vc_r = proscenia::decode_video_clip(buf, ver, false);
            PROSCENIA_EXPECT(vc_r.has_value());
            if (vc_r) {
                const auto& vc = vc_r.value();
                PROSCENIA_EXPECT(vc.name == "intro_op");
                PROSCENIA_EXPECT(vc.width == 1280u && vc.height == 720u);
                PROSCENIA_EXPECT(vc.frame_count == 300u);
                PROSCENIA_EXPECT(vc.frame_rate == 30.0);
                PROSCENIA_EXPECT(vc.audio_channel_counts.size() == 1u &&
                                 vc.audio_channel_counts[0] == 2u);
                PROSCENIA_EXPECT(vc.audio_sample_rates.size() == 1u &&
                                 vc.audio_sample_rates[0] == 48000u);
                PROSCENIA_EXPECT(vc.resource_source == "archive:/CAB-test/CAB-test.resource");
                PROSCENIA_EXPECT(vc.resource_offset == 128u && vc.resource_size == 4096u);
            }
        }

        // 2) Unity 6000.0 VideoClip (with m_VideoShaders + m_sRGB)
        {
            std::vector<uint8_t> buf;
            push_aligned_str(buf, "act01");
            push_aligned_str(buf, "Assets/Movies/act01.m4v");
            push_u32_le(buf, 1920u);
            push_u32_le(buf, 1080u);
            push_u32_le(buf, 1920u);
            push_u32_le(buf, 1080u);
            push_u32_le(buf, 1u);
            push_u32_le(buf, 1u);
            push_f64_le(buf, 24.0);
            push_u64_le(buf, 2462u);
            push_u32_le(buf, 0u);
            push_u32_le(buf, 1u);
            push_u16_le(buf, 2u);
            push_align4(buf);
            push_u32_le(buf, 1u);
            push_u32_le(buf, 48000u);
            push_u32_le(buf, 1u);
            push_aligned_str(buf, "ja");
            push_u32_le(buf, 0u); // m_VideoShaders count
            push_aligned_str(buf, "archive:/CAB-6000/CAB-6000.resource");
            push_u64_le(buf, 0u);
            push_u64_le(buf, 9999u);
            buf.push_back(0u); // m_HasSplitAlpha
            buf.push_back(1u); // m_sRGB

            auto ver = proscenia::UnityVersion::parse("6000.0.48f1").value();
            auto vc_r = proscenia::decode_video_clip(buf, ver, false);
            PROSCENIA_EXPECT(vc_r.has_value());
            if (vc_r) {
                const auto& vc = vc_r.value();
                PROSCENIA_EXPECT(vc.name == "act01");
                PROSCENIA_EXPECT(vc.width == 1920u && vc.height == 1080u);
                PROSCENIA_EXPECT(vc.frame_count == 2462u);
                PROSCENIA_EXPECT(vc.srgb);
                PROSCENIA_EXPECT(vc.resource_source == "archive:/CAB-6000/CAB-6000.resource");
                PROSCENIA_EXPECT(vc.resource_size == 9999u);
            }
        }

        // 3) Unity 6000.0 VideoPlayer
        {
            std::vector<uint8_t> buf;
            push_pptr_le(buf, 0, 101);
            buf.push_back(1u);
            push_align4(buf);
            push_pptr_le(buf, 1, 202); // m_VideoClip
            push_f32_le(buf, 0.75f);
            push_u32_le(buf, 0u);
            push_pptr_le(buf, 0, 303); // m_TargetCamera
            push_pptr_le(buf, 0, 404); // m_TargetTexture
            push_pptr_le(buf, 0, 505); // m_TargetMaterialRenderer
            push_aligned_str(buf, "_BaseMap");
            push_u32_le(buf, 2u); // RenderTexture
            push_u32_le(buf, 3u); // FitInside
            push_u32_le(buf, 0u); // VideoClip
            push_u32_le(buf, 2u); // m_TimeUpdateMode (2022.2+)
            push_f32_le(buf, 1.5f);
            push_u32_le(buf, 2u); // Direct
            push_u32_le(buf, 0u); // m_TargetAudioSources
            push_u32_le(buf, 1u); // m_DirectAudioVolumes
            push_f32_le(buf, 0.6f);
            push_aligned_str(buf, "movies/test.mp4");
            push_u32_le(buf, 1u);
            buf.push_back(1u);
            push_align4(buf);
            push_u32_le(buf, 1u);
            buf.push_back(0u);
            push_align4(buf);
            push_u16_le(buf, 1u);
            push_align4(buf);
            buf.push_back(1u); // playOnAwake
            buf.push_back(1u); // skipOnDrop
            buf.push_back(1u); // looping
            buf.push_back(0u); // waitForFirstFrame

            auto ver = proscenia::UnityVersion::parse("6000.0.48f1").value();
            auto vp_r = proscenia::decode_video_player(buf, ver, false);
            PROSCENIA_EXPECT(vp_r.has_value());
            if (vp_r) {
                const auto& vp = vp_r.value();
                PROSCENIA_EXPECT(vp.game_object.path_id == 101);
                PROSCENIA_EXPECT(vp.video_clip.path_id == 202);
                PROSCENIA_EXPECT(vp.target_texture.path_id == 404);
                PROSCENIA_EXPECT(vp.target_material_property == "_BaseMap");
                PROSCENIA_EXPECT(vp.render_mode == 2);
                PROSCENIA_EXPECT(vp.aspect_ratio == 3);
                PROSCENIA_EXPECT(vp.url == "movies/test.mp4");
                PROSCENIA_EXPECT(vp.play_on_awake && vp.looping && !vp.wait_for_first_frame);
            }
        }
    });

    proscenia::test::register_test("assets.bundle_extract_node_range_uncompressed", [] {
        // Synthetic UnityFS v6 with one uncompressed 256-byte node containing ascending bytes.
        std::vector<uint8_t> payload(256u);
        for (size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<uint8_t>((i * 3u + 7u) & 0xFFu);
        }
        auto push_be32 = [](std::vector<uint8_t>& out, uint32_t v) {
            out.push_back(static_cast<uint8_t>((v >> 24u) & 0xFFu));
            out.push_back(static_cast<uint8_t>((v >> 16u) & 0xFFu));
            out.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
            out.push_back(static_cast<uint8_t>(v & 0xFFu));
        };
        auto push_be64 = [&](std::vector<uint8_t>& out, uint64_t v) {
            push_be32(out, static_cast<uint32_t>(v >> 32u));
            push_be32(out, static_cast<uint32_t>(v & 0xFFFFFFFFu));
        };
        auto push_be16 = [](std::vector<uint8_t>& out, uint16_t v) {
            out.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
            out.push_back(static_cast<uint8_t>(v & 0xFFu));
        };
        auto push_cstr = [](std::vector<uint8_t>& out, const std::string& s) {
            out.insert(out.end(), s.begin(), s.end());
            out.push_back(0u);
        };

        std::vector<uint8_t> info;
        info.resize(16u, 0u); // uncompressedDataHash
        push_be32(info, 1u);
        push_be32(info, static_cast<uint32_t>(payload.size()));
        push_be32(info, static_cast<uint32_t>(payload.size()));
        push_be16(info, 0x0040u); // uncompressed block
        push_be32(info, 1u);
        push_be64(info, 0u);
        push_be64(info, static_cast<uint64_t>(payload.size()));
        push_be32(info, 0u);
        push_cstr(info, "CAB-vid.resource");

        std::vector<uint8_t> bundle;
        push_cstr(bundle, "UnityFS");
        push_be32(bundle, 6u);
        push_cstr(bundle, "5.x.x");
        push_cstr(bundle, "2018.2.19f1");
        const size_t total_sz_off = bundle.size();
        push_be64(bundle, 0u); // placeholder
        push_be32(bundle, static_cast<uint32_t>(info.size()));
        push_be32(bundle, static_cast<uint32_t>(info.size()));
        push_be32(bundle, 0x0040u); // uncompressed inline blocksInfo
        bundle.insert(bundle.end(), info.begin(), info.end());
        bundle.insert(bundle.end(), payload.begin(), payload.end());
        const uint64_t total_sz = static_cast<uint64_t>(bundle.size());
        for (int i = 0; i < 8; ++i) {
            bundle[total_sz_off + static_cast<size_t>(i)] =
                static_cast<uint8_t>((total_sz >> ((7 - i) * 8)) & 0xFFu);
        }

        auto dir_r = proscenia::AssetBundleDirectory::parse(bundle);
        PROSCENIA_EXPECT(dir_r.has_value());
        if (dir_r) {
            auto s1 = dir_r.value().extract_node_range(bundle, "CAB-vid.resource", 37u, 64u);
            PROSCENIA_EXPECT(s1.has_value());
            if (s1) {
                PROSCENIA_EXPECT(s1.value().size() == 64u);
                for (size_t i = 0; i < 64u; ++i) {
                    PROSCENIA_EXPECT(s1.value()[i] == payload[37u + i]);
                }
            }
            auto s2 = dir_r.value().extract_node_range(bundle, "CAB-vid.resource", 200u, 56u);
            PROSCENIA_EXPECT(s2.has_value());
            if (s2) {
                PROSCENIA_EXPECT(s2.value().size() == 56u);
                for (size_t i = 0; i < 56u; ++i) {
                    PROSCENIA_EXPECT(s2.value()[i] == payload[200u + i]);
                }
            }
        }
    });
}
