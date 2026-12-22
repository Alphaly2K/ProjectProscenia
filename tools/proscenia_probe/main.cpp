#include "proscenia/assets/asset_bundle.hpp"
#include "proscenia/assets/asset_database.hpp"
#include "proscenia/assets/binary_reader.hpp"
#include "proscenia/assets/boot_manifests.hpp"
#include "proscenia/assets/class_ids.hpp"
#include "proscenia/assets/clr_metadata_probe.hpp"
#include "proscenia/assets/fsb5.hpp"
#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/assets/player_probe.hpp"
#include "proscenia/assets/serialized_file.hpp"
#include "proscenia/assets/shader_probe.hpp"
#include "proscenia/engine/scene_loader.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

const char* platform_name(proscenia::DetectedPlatform p) noexcept {
    switch (p) {
        case proscenia::DetectedPlatform::Windows: return "windows";
        case proscenia::DetectedPlatform::Android: return "android";
        case proscenia::DetectedPlatform::MacOS: return "macos";
        case proscenia::DetectedPlatform::Linux: return "linux";
        case proscenia::DetectedPlatform::Unknown: return "unknown";
    }
    return "unknown";
}

const char* backend_name(proscenia::DetectedScriptingBackend b) noexcept {
    switch (b) {
        case proscenia::DetectedScriptingBackend::Mono: return "mono";
        case proscenia::DetectedScriptingBackend::Il2Cpp: return "il2cpp";
        case proscenia::DetectedScriptingBackend::Unknown: return "unknown";
    }
    return "unknown";
}

const char* compression_name(proscenia::BundleCompressionKind k) noexcept {
    switch (k) {
        case proscenia::BundleCompressionKind::None: return "none";
        case proscenia::BundleCompressionKind::Lzma: return "lzma";
        case proscenia::BundleCompressionKind::Lz4: return "lz4";
        case proscenia::BundleCompressionKind::Lz4Hc: return "lz4hc";
        case proscenia::BundleCompressionKind::Lzham: return "lzham";
        case proscenia::BundleCompressionKind::Unknown: return "unknown";
    }
    return "unknown";
}

void dump_serialized_classes(const proscenia::SerializedFile& sf) {
    std::map<int32_t, size_t> counts;
    for (const auto& obj : sf.objects) {
        ++counts[obj.class_id];
    }
    std::vector<std::pair<int32_t, size_t>> sorted(counts.begin(), counts.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });
    for (const auto& [cid, count] : sorted) {
        const auto name = proscenia::unity_class_id_name(cid);
        std::printf("  class[%d] (%.*s): %zu\n", cid, static_cast<int>(name.size()), name.data(),
                    count);
    }
}

void dump_decoded_section(const proscenia::SerializedFile& sf, std::span<const uint8_t> raw,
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
                auto go = proscenia::decode_game_object(payload.value(), sf.header.big_endian);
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
                auto tr = proscenia::decode_transform(payload.value(), sf.header.big_endian);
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
            auto ms = payload ? proscenia::decode_mono_script(payload.value(), sf.header.big_endian)
                              : proscenia::Result<proscenia::MonoScriptAsset>::fail(
                                    proscenia::ErrorCode::FormatError, "payload error");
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
            auto tex = payload ? proscenia::decode_texture2d_meta(payload.value(), sf.unity_version,
                                                               sf.header.big_endian)
                               : proscenia::Result<proscenia::Texture2DMeta>::fail(
                                     proscenia::ErrorCode::FormatError, "payload error");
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
            std::printf("  format[%d] (%s): %zu\n", fmt, proscenia::texture_format_name(fmt), cnt);
        }
    } else if (mode == "--audio") {
        std::map<int32_t, size_t> fmt_counts;
        size_t with_source = 0;
        for (const auto& obj : sf.objects) {
            if (obj.class_id != 83) continue;
            auto payload = sf.object_payload(raw, obj);
            auto clip = payload
                            ? proscenia::decode_audio_clip_meta(payload.value(), sf.header.big_endian)
                            : proscenia::Result<proscenia::AudioClipMeta>::fail(
                                  proscenia::ErrorCode::FormatError, "payload error");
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
            std::printf("  compression[%d] (%s): %zu\n", fmt, proscenia::audio_compression_name(fmt),
                        cnt);
        }
    } else if (mode == "--text") {
        for (const auto& obj : sf.objects) {
            if (obj.class_id != 49) continue;
            auto payload = sf.object_payload(raw, obj);
            auto ta = payload ? proscenia::decode_text_asset(payload.value(), sf.header.big_endian)
                              : proscenia::Result<proscenia::TextAssetData>::fail(
                                    proscenia::ErrorCode::FormatError, "payload error");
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
    } else if (mode == "--ugui") {
        size_t rt_ok = 0, rt_fail = 0, cv_ok = 0, cv_fail = 0, cg_ok = 0, cg_fail = 0;
        for (const auto& obj : sf.objects) {
            auto payload = sf.object_payload(raw, obj);
            if (!payload) continue;
            if (obj.class_id == 224) {
                if (proscenia::decode_rect_transform(payload.value(), sf.header.big_endian)) {
                    ++rt_ok;
                } else {
                    ++rt_fail;
                }
            } else if (obj.class_id == 223) {
                if (proscenia::decode_canvas(payload.value(), sf.unity_version,
                                          sf.header.big_endian)) {
                    ++cv_ok;
                } else {
                    ++cv_fail;
                }
            } else if (obj.class_id == 225) {
                if (proscenia::decode_canvas_group(payload.value(), sf.header.big_endian)) {
                    ++cg_ok;
                } else {
                    ++cg_fail;
                }
            }
        }
        std::printf("RectTransform ok=%zu fail=%zu\n", rt_ok, rt_fail);
        std::printf("Canvas        ok=%zu fail=%zu\n", cv_ok, cv_fail);
        std::printf("CanvasGroup   ok=%zu fail=%zu\n", cg_ok, cg_fail);
    } else if (mode == "--sprites") {
        for (const auto& obj : sf.objects) {
            if (obj.class_id != 213) continue;
            auto payload = sf.object_payload(raw, obj);
            auto sp = payload ? proscenia::decode_sprite(payload.value(), sf.header.big_endian)
                              : proscenia::Result<proscenia::SpriteAsset>::fail(
                                    proscenia::ErrorCode::FormatError, "payload error");
            if (!sp) {
                ++fail;
                continue;
            }
            ++ok;
        }
        std::printf("decoded_ok=%zu decoded_fail=%zu\n", ok, fail);
    } else if (mode == "--cameras") {
        for (const auto& obj : sf.objects) {
            if (obj.class_id != 20) continue;
            auto payload = sf.object_payload(raw, obj);
            auto cam = payload ? proscenia::decode_camera(payload.value(), sf.unity_version,
                                                       sf.header.big_endian)
                               : proscenia::Result<proscenia::CameraAsset>::fail(
                                     proscenia::ErrorCode::FormatError, "payload error");
            if (!cam) {
                ++fail;
                continue;
            }
            ++ok;
            std::printf("  Camera path_id=%lld ortho=%d orthoSize=%.2f fov=%.2f near=%.2f far=%.2f "
                        "depth=%.2f\n",
                        static_cast<long long>(obj.path_id), cam.value().orthographic ? 1 : 0,
                        static_cast<double>(cam.value().orthographic_size),
                        static_cast<double>(cam.value().field_of_view),
                        static_cast<double>(cam.value().near_clip),
                        static_cast<double>(cam.value().far_clip),
                        static_cast<double>(cam.value().depth));
        }
        std::printf("decoded_ok=%zu decoded_fail=%zu\n", ok, fail);
    } else if (mode == "--resources") {
        for (const auto& obj : sf.objects) {
            if (obj.class_id == 141) {
                auto payload = sf.object_payload(raw, obj);
                auto bs = payload ? proscenia::decode_build_settings(payload.value(),
                                                                  sf.header.big_endian)
                                  : proscenia::Result<proscenia::BuildSettingsAsset>::fail(
                                        proscenia::ErrorCode::FormatError, "payload error");
                if (bs) {
                    std::printf("BuildSettings scenes=%zu\n", bs.value().scenes.size());
                    for (const auto& s : bs.value().scenes) {
                        std::printf("  scene: %s\n", s.c_str());
                    }
                }
            } else if (obj.class_id == 147) {
                auto payload = sf.object_payload(raw, obj);
                auto rm = payload ? proscenia::decode_resource_manager(payload.value(),
                                                                    sf.header.big_endian)
                                  : proscenia::Result<proscenia::ResourceManagerAsset>::fail(
                                        proscenia::ErrorCode::FormatError, "payload error");
                if (rm) {
                    std::printf("ResourceManager entries=%zu\n", rm.value().entries.size());
                    for (size_t i = 0; i < rm.value().entries.size() && i < 10u; ++i) {
                        std::printf("  [%zu] %s -> (file=%d, path=%lld)\n", i,
                                    rm.value().entries[i].first.c_str(),
                                    rm.value().entries[i].second.file_id,
                                    static_cast<long long>(rm.value().entries[i].second.path_id));
                    }
                }
            }
        }
    } else if (mode.rfind("--res-find=", 0) == 0) {
        const std::string needle = mode.substr(11);
        for (const auto& obj : sf.objects) {
            if (obj.class_id != 147) continue;
            auto payload = sf.object_payload(raw, obj);
            if (!payload) continue;
            auto rm = proscenia::decode_resource_manager(payload.value(), sf.header.big_endian);
            if (!rm) continue;
            size_t hits = 0;
            for (const auto& [k, pp] : rm.value().entries) {
                if (k.find(needle) != std::string::npos) {
                    std::printf("  [match] %s -> (file=%d, path=%lld)\n", k.c_str(), pp.file_id,
                                static_cast<long long>(pp.path_id));
                    ++hits;
                }
            }
            std::printf("res-find \"%s\": %zu matches / %zu total\n", needle.c_str(), hits,
                        rm.value().entries.size());
        }
    } else if (mode == "--behaviours") {
        for (const auto& obj : sf.objects) {
            if (obj.class_id != 114) continue;
            auto payload = sf.object_payload(raw, obj);
            auto mb = payload ? proscenia::decode_mono_behaviour_header(payload.value(),
                                                                     sf.header.big_endian)
                              : proscenia::Result<proscenia::MonoBehaviourHeader>::fail(
                                    proscenia::ErrorCode::FormatError, "payload error");
            if (mb) {
                ++ok;
            } else {
                ++fail;
            }
        }
        std::printf("decoded_ok=%zu decoded_fail=%zu\n", ok, fail);
    } else if (mode == "--shaders") {
        size_t shaders = 0, decomp_ok = 0, decomp_fail = 0, total_blobs = 0;
        std::map<std::string, size_t> stage_sm;
        for (const auto& obj : sf.objects) {
            if (obj.class_id != 48) continue;
            ++shaders;
            auto payload = sf.object_payload(raw, obj);
            if (!payload) continue;
            auto scan_r = proscenia::extract_shader_dxbc(payload.value(), 4u); // 4 = D3D11 DXBC
            if (!scan_r) {
                ++decomp_fail;
                continue;
            }
            ++decomp_ok;
            total_blobs += scan_r.value().blobs.size();
            for (const auto& b : scan_r.value().blobs) {
                std::string key = std::string(proscenia::dxbc_stage_name(b.stage)) + " sm" +
                                  std::to_string(b.major_version) + "." +
                                  std::to_string(b.minor_version);
                ++stage_sm[key];
            }
        }
        std::printf("shaders=%zu decomp_ok=%zu decomp_fail=%zu dxbc_blobs=%zu\n", shaders,
                    decomp_ok, decomp_fail, total_blobs);
        for (const auto& [k, v] : stage_sm) {
            std::printf("  %s: %zu\n", k.c_str(), v);
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr,
                     "Usage: proscenia_probe <unity-dir | .assets | .unity3d> "
                     "[--classes|--scene|--scripts|--textures|--audio|--text]\n");
        return 2;
    }

    const std::string target = argv[1];
    const std::string mode = argc >= 3 ? argv[2] : "";
    std::error_code ec;
    if (fs::is_directory(target, ec)) {
        auto report_r = proscenia::probe_player_directory(target);
        if (!report_r) {
            std::fprintf(stderr, "error: %s\n", report_r.error().message.c_str());
            return 1;
        }
        const auto& r = report_r.value();
        if (mode == "--boot-plan") {
            const fs::path data_dir(r.data_dir_path);
            auto sa_r = proscenia::load_scripting_assemblies(
                (data_dir / "ScriptingAssemblies.json").string());
            auto ri_r = proscenia::load_runtime_initialize_on_loads(
                (data_dir / "RuntimeInitializeOnLoads.json").string());
            if (!sa_r || !ri_r) {
                std::fprintf(stderr, "error loading boot manifests\n");
                return 1;
            }
            std::printf("scripting_assemblies=%zu\n", sa_r.value().names.size());
            std::printf("runtime_init_entries=%zu\n", ri_r.value().size());
            const int32_t order[] = {4, 2, 3, 1, 0};
            for (int32_t phase : order) {
                size_t count = 0;
                for (const auto& e : ri_r.value()) {
                    if (e.load_type == phase) ++count;
                }
                std::printf("  phase %d (%s): %zu hooks\n", phase,
                            proscenia::runtime_init_load_type_name(phase), count);
                size_t shown = 0;
                for (const auto& e : ri_r.value()) {
                    if (e.load_type == phase && shown < 5u) {
                        std::printf("    - %s%s%s::%s [%s]\n", e.namespace_name.c_str(),
                                    e.namespace_name.empty() ? "" : ".", e.class_name.c_str(),
                                    e.method_name.c_str(), e.assembly_name.c_str());
                        ++shown;
                    }
                }
            }
            return 0;
        }
        if (mode == "--clr-audit") {
            const fs::path managed_dir = fs::path(r.data_dir_path) / "Managed";
            size_t dll_ok = 0, dll_fail = 0;
            uint64_t total_icalls = 0;
            std::map<std::string, size_t> pinvoke_modules;
            std::map<std::string, size_t> runtime_vers;
            for (const auto& entry : fs::directory_iterator(managed_dir, ec)) {
                if (ec || !entry.is_regular_file()) continue;
                const std::string ext = entry.path().extension().string();
                if (ext != ".dll" && ext != ".DLL") continue;
                auto mr = proscenia::probe_clr_assembly_file(entry.path().string());
                if (!mr) {
                    ++dll_fail;
                    continue;
                }
                ++dll_ok;
                const auto& rep = mr.value();
                ++runtime_vers[rep.runtime_version];
                total_icalls += rep.internal_call_method_count;
                for (const auto& pi : rep.pinvokes) {
                    ++pinvoke_modules[pi.module_name];
                }
                if (rep.internal_call_method_count > 0 &&
                    (rep.assembly_name.rfind("UnityEngine", 0) == 0 ||
                     rep.assembly_name == "mscorlib" ||
                     rep.assembly_name == "Live2D.Cubism" ||
                     rep.assembly_name == "Assembly-CSharp")) {
                    std::printf("  asm=%s ver=%s types=%u methods=%u icalls=%u pinvokes=%zu\n",
                                rep.assembly_name.c_str(), rep.runtime_version.c_str(),
                                rep.type_def_count, rep.method_def_count,
                                rep.internal_call_method_count, rep.pinvokes.size());
                }
            }
            std::printf("clr_audit ok=%zu fail=%zu total_icalls=%llu\n", dll_ok, dll_fail,
                        static_cast<unsigned long long>(total_icalls));
            for (const auto& [v, c] : runtime_vers) {
                std::printf("  runtime_version %s: %zu dlls\n", v.c_str(), c);
            }
            std::printf("  pinvoke_modules=%zu\n", pinvoke_modules.size());
            std::vector<std::pair<std::string, size_t>> sorted(pinvoke_modules.begin(),
                                                               pinvoke_modules.end());
            std::sort(sorted.begin(), sorted.end(),
                      [](const auto& a, const auto& b) { return a.second > b.second; });
            for (size_t i = 0; i < sorted.size() && i < 20u; ++i) {
                std::printf("    %s: %zu imports\n", sorted[i].first.c_str(), sorted[i].second);
            }
            return dll_fail == 0 ? 0 : 1;
        }
        if (mode == "--load-scene") {
            const std::string scene_name = argc >= 4 ? argv[3] : "level0";
            proscenia::AssetDatabase db(r.data_dir_path);
            if (auto g = db.load_global_indices(); !g) {
                std::fprintf(stderr, "warning: global indices: %s\n", g.error().message.c_str());
            }
            proscenia::SceneWorld world;
            auto stats_r = proscenia::load_scene_into_world(db, scene_name, world);
            if (!stats_r) {
                std::fprintf(stderr, "error: %s\n", stats_r.error().message.c_str());
                return 1;
            }
            const auto& st = stats_r.value();
            std::printf(
                "scene=%s resources=%zu go=%zu tr=%zu rt=%zu cam=%zu behaviours=%zu "
                "unresolved=%zu errors=%zu\n",
                scene_name.c_str(), db.resource_entry_count(), st.game_objects, st.transforms,
                st.rect_transforms, st.cameras, st.behaviours, st.unresolved_scripts,
                st.decode_errors);
            for (const auto& cid : world.behaviour_ids()) {
                if (const auto* slot = world.find_behaviour(cid)) {
                    const auto* go = world.find_game_object(slot->owner_go);
                    std::printf("  behaviour on \"%s\": %s (enabled=%d)\n",
                                go ? go->name.c_str() : "?", slot->type_name.c_str(),
                                slot->enabled ? 1 : 0);
                }
            }
            return 0;
        }
        if (mode == "--verify-streams") {
            const std::string asset_name = argc >= 4 ? argv[3] : "resources.assets";
            proscenia::AssetDatabase db(r.data_dir_path);
            auto sf_r = db.load_file(asset_name);
            if (!sf_r) {
                std::fprintf(stderr, "error: %s\n", sf_r.error().message.c_str());
                return 1;
            }
            const auto& sf = *sf_r.value();
            size_t tex_ok = 0, tex_fail = 0, tex_skip_inline = 0;
            size_t fsb_ok = 0, fsb_fail = 0;
            for (const auto& obj : sf.file.objects) {
                auto payload_r = sf.file.object_payload(sf.raw_bytes, obj);
                if (!payload_r) continue;
                if (obj.class_id == 28) {
                    auto meta_r = proscenia::decode_texture2d_meta(
                        payload_r.value(), sf.file.unity_version, sf.file.header.big_endian);
                    if (!meta_r) {
                        ++tex_fail;
                        continue;
                    }
                    if (meta_r.value().stream_data.path.empty()) {
                        auto inline_r = db.decode_texture_rgba8(sf, meta_r.value(), payload_r.value());
                        if (inline_r) {
                            ++tex_ok;
                        } else {
                            ++tex_skip_inline;
                        }
                        continue;
                    }
                    auto img_r = db.decode_texture_rgba8(sf, meta_r.value(), payload_r.value());
                    if (img_r) {
                        ++tex_ok;
                    } else {
                        ++tex_fail;
                        std::printf("  [tex fail] %s fmt=%d: %s\n", meta_r.value().name.c_str(),
                                    meta_r.value().texture_format, img_r.error().message.c_str());
                    }
                } else if (obj.class_id == 83) {
                    auto clip_r = proscenia::decode_audio_clip_meta(payload_r.value(),
                                                                 sf.file.header.big_endian);
                    if (!clip_r || clip_r.value().resource_source.empty()) {
                        ++fsb_fail;
                        continue;
                    }
                    const uint64_t peek = clip_r.value().resource_size < 4096u
                                              ? clip_r.value().resource_size
                                              : 4096u;
                    auto slice_r = db.read_stream_slice(clip_r.value().resource_source,
                                                        clip_r.value().resource_offset, peek);
                    if (slice_r && proscenia::Fsb5Bank::parse(slice_r.value())) {
                        ++fsb_ok;
                    } else {
                        ++fsb_fail;
                        std::printf("  [fsb fail] %s\n", clip_r.value().name.c_str());
                    }
                }
            }
            std::printf("asset=%s textures_decoded=%zu tex_inline_skipped=%zu tex_fail=%zu "
                        "fsb5_ok=%zu fsb5_fail=%zu\n",
                        asset_name.c_str(), tex_ok, tex_skip_inline, tex_fail, fsb_ok, fsb_fail);
            return (tex_fail == 0 && fsb_fail == 0) ? 0 : 1;
        }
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
        std::printf("mono_dir=%s\n", r.has_mono_dir ? "yes" : "no");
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

    if (mode == "--clr") {
        auto mr = proscenia::probe_clr_assembly_file(target);
        if (!mr) {
            std::fprintf(stderr, "error: %s\n", mr.error().message.c_str());
            return 1;
        }
        const auto& rep = mr.value();
        std::printf("assembly=%s runtime=%s pe64=%d types=%u methods=%u icalls=%u pinvokes=%zu\n",
                    rep.assembly_name.c_str(), rep.runtime_version.c_str(), rep.is_pe64 ? 1 : 0,
                    rep.type_def_count, rep.method_def_count, rep.internal_call_method_count,
                    rep.pinvokes.size());
        for (const auto& pi : rep.pinvokes) {
            std::printf("  pinvoke: %s :: %s\n", pi.module_name.c_str(), pi.entry_name.c_str());
        }
        return 0;
    }

    if (mode == "--fsb5") {
        auto pref_r = proscenia::read_file_prefix(target, 1024u * 1024u);
        if (!pref_r) {
            std::fprintf(stderr, "error: %s\n", pref_r.error().message.c_str());
            return 1;
        }
        auto fsb_r = proscenia::Fsb5Bank::parse(pref_r.value());
        if (!fsb_r) {
            std::fprintf(stderr, "error: %s\n", fsb_r.error().message.c_str());
            return 1;
        }
        const auto& b = fsb_r.value();
        std::printf("kind=FSB5 version=%u mode=%s samples=%zu data_offset=%llu data_size=%u\n",
                    b.version, b.mode_name(), b.samples.size(),
                    static_cast<unsigned long long>(b.data_section_offset), b.data_section_size);
        for (size_t i = 0; i < b.samples.size() && i < 10u; ++i) {
            const auto& s = b.samples[i];
            std::printf("  sample[%zu] name=\"%s\" freq=%u ch=%u samples=%llu size=%llu crc=0x%08x\n",
                        i, s.name.c_str(), s.frequency, s.channels,
                        static_cast<unsigned long long>(s.samples),
                        static_cast<unsigned long long>(s.data_size), s.vorbis_crc32);
        }
        return 0;
    }

    if (auto bundle_r = proscenia::AssetBundleHeader::probe_file(target); bundle_r) {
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

    auto raw_r = proscenia::read_file_bytes(target);
    if (!raw_r) {
        std::fprintf(stderr, "error: %s\n", raw_r.error().message.c_str());
        return 1;
    }
    auto sf_r = proscenia::SerializedFile::parse(raw_r.value());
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
