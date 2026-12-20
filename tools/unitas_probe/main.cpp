#include "unitas/assets/asset_bundle.hpp"
#include "unitas/assets/binary_reader.hpp"
#include "unitas/assets/class_ids.hpp"
#include "unitas/assets/object_decoders.hpp"
#include "unitas/assets/player_probe.hpp"
#include "unitas/assets/serialized_file.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

const char* platform_name(unitas::DetectedPlatform p) noexcept {
    switch (p) {
        case unitas::DetectedPlatform::Windows: return "windows";
        case unitas::DetectedPlatform::Android: return "android";
        case unitas::DetectedPlatform::MacOS: return "macos";
        case unitas::DetectedPlatform::Linux: return "linux";
        case unitas::DetectedPlatform::Unknown: return "unknown";
    }
    return "unknown";
}

const char* backend_name(unitas::DetectedScriptingBackend b) noexcept {
    switch (b) {
        case unitas::DetectedScriptingBackend::Mono: return "mono";
        case unitas::DetectedScriptingBackend::Il2Cpp: return "il2cpp";
        case unitas::DetectedScriptingBackend::Unknown: return "unknown";
    }
    return "unknown";
}

const char* compression_name(unitas::BundleCompressionKind k) noexcept {
    switch (k) {
        case unitas::BundleCompressionKind::None: return "none";
        case unitas::BundleCompressionKind::Lzma: return "lzma";
        case unitas::BundleCompressionKind::Lz4: return "lz4";
        case unitas::BundleCompressionKind::Lz4Hc: return "lz4hc";
        case unitas::BundleCompressionKind::Lzham: return "lzham";
        case unitas::BundleCompressionKind::Unknown: return "unknown";
    }
    return "unknown";
}

void dump_serialized_classes(const unitas::SerializedFile& sf) {
    std::map<int32_t, size_t> counts;
    for (const auto& obj : sf.objects) {
        ++counts[obj.class_id];
    }
    std::vector<std::pair<int32_t, size_t>> sorted(counts.begin(), counts.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });
    for (const auto& [cid, count] : sorted) {
        const auto name = unitas::unity_class_id_name(cid);
        std::printf("  class[%d] (%.*s): %zu\n", cid, static_cast<int>(name.size()), name.data(),
                    count);
    }
}

void dump_decoded_section(const unitas::SerializedFile& sf, std::span<const uint8_t> raw,
                          const std::string& mode) {
    size_t ok = 0;
    size_t fail = 0;
    if (mode == "--scene") {
        for (const auto& obj : sf.objects) {
            auto payload = sf.object_payload(raw, obj);
            if (!payload) {
                ++fail;
                continue;
            }
            if (obj.class_id == 1) {
                auto go = unitas::decode_game_object(payload.value(), sf.header.big_endian);
                if (!go) {
                    ++fail;
                    std::printf("  [err] GameObject path_id=%lld: %s\n",
                                static_cast<long long>(obj.path_id), go.error().message.c_str());
                    continue;
                }
                ++ok;
                std::printf("  GameObject path_id=%lld name=\"%s\" active=%d layer=%u comps=%zu\n",
                            static_cast<long long>(obj.path_id), go.value().name.c_str(),
                            go.value().is_active ? 1 : 0, go.value().layer,
                            go.value().components.size());
            } else if (obj.class_id == 4) {
                auto tr = unitas::decode_transform(payload.value(), sf.header.big_endian);
                if (!tr) {
                    ++fail;
                    std::printf("  [err] Transform path_id=%lld: %s\n",
                                static_cast<long long>(obj.path_id), tr.error().message.c_str());
                    continue;
                }
                ++ok;
                std::printf(
                    "  Transform path_id=%lld go=%lld parent=%lld pos=(%.2f,%.2f,%.2f) "
                    "children=%zu\n",
                    static_cast<long long>(obj.path_id),
                    static_cast<long long>(tr.value().game_object.path_id),
                    static_cast<long long>(tr.value().father.path_id),
                    static_cast<double>(tr.value().local_position.x),
                    static_cast<double>(tr.value().local_position.y),
                    static_cast<double>(tr.value().local_position.z), tr.value().children.size());
            }
        }
        std::printf("decoded_ok=%zu decoded_fail=%zu\n", ok, fail);
    } else if (mode == "--scripts") {
        std::map<std::string, size_t> asm_counts;
        for (const auto& obj : sf.objects) {
            if (obj.class_id != 115) continue;
            auto payload = sf.object_payload(raw, obj);
            auto ms = payload ? unitas::decode_mono_script(payload.value(), sf.header.big_endian)
                              : unitas::Result<unitas::MonoScriptAsset>::fail(
                                    unitas::ErrorCode::FormatError, "payload error");
            if (!ms) {
                ++fail;
                continue;
            }
            ++ok;
            ++asm_counts[ms.value().assembly_name];
        }
        std::printf("decoded_ok=%zu decoded_fail=%zu assemblies=%zu\n", ok, fail,
                    asm_counts.size());
        std::vector<std::pair<std::string, size_t>> sorted(asm_counts.begin(), asm_counts.end());
        std::sort(sorted.begin(), sorted.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        for (size_t i = 0; i < sorted.size() && i < 20u; ++i) {
            std::printf("  %s: %zu\n", sorted[i].first.c_str(), sorted[i].second);
        }
    } else if (mode == "--textures") {
        std::map<int32_t, size_t> fmt_counts;
        size_t streamed = 0;
        for (const auto& obj : sf.objects) {
            if (obj.class_id != 28) continue;
            auto payload = sf.object_payload(raw, obj);
            auto tex = payload ? unitas::decode_texture2d_meta(payload.value(), sf.unity_version,
                                                               sf.header.big_endian)
                               : unitas::Result<unitas::Texture2DMeta>::fail(
                                     unitas::ErrorCode::FormatError, "payload error");
            if (!tex) {
                ++fail;
                continue;
            }
            ++ok;
            ++fmt_counts[tex.value().texture_format];
            if (!tex.value().stream_data.path.empty()) {
                ++streamed;
            }
        }
        std::printf("decoded_ok=%zu decoded_fail=%zu streamed=%zu\n", ok, fail, streamed);
        for (const auto& [fmt, cnt] : fmt_counts) {
            std::printf("  format[%d] (%s): %zu\n", fmt, unitas::texture_format_name(fmt), cnt);
        }
    } else if (mode == "--audio") {
        std::map<int32_t, size_t> fmt_counts;
        size_t with_source = 0;
        for (const auto& obj : sf.objects) {
            if (obj.class_id != 83) continue;
            auto payload = sf.object_payload(raw, obj);
            auto clip = payload
                            ? unitas::decode_audio_clip_meta(payload.value(), sf.header.big_endian)
                            : unitas::Result<unitas::AudioClipMeta>::fail(
                                  unitas::ErrorCode::FormatError, "payload error");
            if (!clip) {
                ++fail;
                continue;
            }
            ++ok;
            ++fmt_counts[clip.value().compression_format];
            if (!clip.value().resource_source.empty()) {
                ++with_source;
            }
        }
        std::printf("decoded_ok=%zu decoded_fail=%zu external_stream=%zu\n", ok, fail, with_source);
        for (const auto& [fmt, cnt] : fmt_counts) {
            std::printf("  compression[%d] (%s): %zu\n", fmt, unitas::audio_compression_name(fmt),
                        cnt);
        }
    } else if (mode == "--text") {
        for (const auto& obj : sf.objects) {
            if (obj.class_id != 49) continue;
            auto payload = sf.object_payload(raw, obj);
            auto ta = payload ? unitas::decode_text_asset(payload.value(), sf.header.big_endian)
                              : unitas::Result<unitas::TextAssetData>::fail(
                                    unitas::ErrorCode::FormatError, "payload error");
            if (!ta) {
                ++fail;
                continue;
            }
            ++ok;
            std::printf("  TextAsset path_id=%lld name=\"%s\" bytes=%zu\n",
                        static_cast<long long>(obj.path_id), ta.value().name.c_str(),
                        ta.value().script.size());
        }
        std::printf("decoded_ok=%zu decoded_fail=%zu\n", ok, fail);
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr,
                     "Usage: unitas_probe <unity-dir | .assets | .unity3d> "
                     "[--classes|--scene|--scripts|--textures|--audio|--text]\n");
        return 2;
    }

    const std::string target = argv[1];
    const std::string mode = argc >= 3 ? argv[2] : "";
    std::error_code ec;
    if (fs::is_directory(target, ec)) {
        auto report_r = unitas::probe_player_directory(target);
        if (!report_r) {
            std::fprintf(stderr, "error: %s\n", report_r.error().message.c_str());
            return 1;
        }
        const auto& r = report_r.value();
        std::printf("root=%s\n", r.root_path.c_str());
        std::printf("data_dir=%s\n", r.data_dir_path.c_str());
        if (!r.company_name.empty() || !r.product_name.empty()) {
            std::printf("app=%s / %s\n", r.company_name.c_str(), r.product_name.c_str());
        }
        std::printf("platform=%s\n", platform_name(r.platform));
        std::printf("bits=%u\n", r.pointer_bits);
        std::printf("backend=%s\n", backend_name(r.scripting_backend));
        std::printf("version=%s\n",
                    r.unity_version.is_valid() ? r.unity_version.raw.c_str() : "unknown");
        std::printf("mono_bleeding_edge=%s\n", r.has_mono_bleeding_edge ? "yes" : "no");
        std::printf("managed_dlls=%zu\n", r.managed_dll_names.size());
        std::printf("native_plugins=%zu\n", r.native_plugin_names.size());
        for (const auto& plugin : r.native_plugin_names) {
            std::printf("  plugin: %s\n", plugin.c_str());
        }
        std::printf("asset_files=%zu\n", r.serialized_asset_files.size());
        std::printf("data_unity3d=%s\n", r.has_data_unity3d ? "yes" : "no");
        std::printf("global_metadata=%s\n", r.has_global_metadata ? "yes" : "no");
        std::printf("summary=%s\n", r.summary.c_str());
        return 0;
    }

    if (auto bundle_r = unitas::AssetBundleHeader::probe_file(target); bundle_r) {
        const auto& h = bundle_r.value();
        std::printf("kind=UnityFS\n");
        std::printf("format_version=%u\n", h.format_version);
        std::printf("player_version=%s\n", h.player_version.c_str());
        std::printf("engine_version=%s\n", h.engine_version.raw.c_str());
        std::printf("total_size=%llu\n", static_cast<unsigned long long>(h.total_size));
        std::printf("info_compression=%s\n", compression_name(h.info_compression));
        std::printf("blocks_info_at_end=%s\n", h.blocks_info_at_end ? "yes" : "no");
        return 0;
    }

    auto raw_r = unitas::read_file_bytes(target);
    if (!raw_r) {
        std::fprintf(stderr, "error: %s\n", raw_r.error().message.c_str());
        return 1;
    }
    auto sf_r = unitas::SerializedFile::parse(raw_r.value());
    if (!sf_r) {
        std::fprintf(stderr, "error: %s\n", sf_r.error().message.c_str());
        return 1;
    }
    const auto& sf = sf_r.value();
    std::printf("kind=SerializedFile\n");
    std::printf("format_version=%u\n", sf.header.format_version);
    std::printf("unity_version=%s\n", sf.unity_version.raw.c_str());
    std::printf("target_platform=%d\n", sf.target_platform);
    std::printf("type_tree_enabled=%s\n", sf.type_tree_enabled ? "yes" : "no");
    std::printf("types=%zu\n", sf.types.size());
    std::printf("objects=%zu\n", sf.objects.size());
    std::printf("externals=%zu\n", sf.externals.size());
    if (mode == "--classes") {
        dump_serialized_classes(sf);
    } else if (!mode.empty()) {
        dump_decoded_section(sf, raw_r.value(), mode);
    }
    return 0;
}
