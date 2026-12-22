#include "proscenia/assets/player_probe.hpp"

#include "proscenia/assets/asset_bundle.hpp"
#include "proscenia/assets/binary_reader.hpp"
#include "proscenia/assets/serialized_file.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace proscenia {

namespace {

uint32_t probe_pe_bits(const fs::path& exe_path) {
    auto bytes_r = read_file_prefix(exe_path.string(), 4096u);
    if (!bytes_r) {
        return 0;
    }
    const auto& b = bytes_r.value();
    if (b.size() < 0x40 || b[0] != 'M' || b[1] != 'Z') {
        return 0;
    }
    const uint32_t pe_off = static_cast<uint32_t>(b[0x3C]) | (static_cast<uint32_t>(b[0x3D]) << 8) |
                            (static_cast<uint32_t>(b[0x3E]) << 16) |
                            (static_cast<uint32_t>(b[0x3F]) << 24);
    if (static_cast<size_t>(pe_off) + 6u > b.size()) {
        return 0;
    }
    if (b[pe_off] != 'P' || b[pe_off + 1] != 'E' || b[pe_off + 2] != 0 || b[pe_off + 3] != 0) {
        return 0;
    }
    const uint16_t machine =
        static_cast<uint16_t>(b[pe_off + 4] | (static_cast<uint16_t>(b[pe_off + 5]) << 8));
    if (machine == 0x8664u || machine == 0xAA64u) {
        return 64;
    }
    if (machine == 0x014Cu) {
        return 32;
    }
    return 0;
}

bool ends_with_ci(const std::string& text, const std::string& suffix) {
    if (text.size() < suffix.size()) {
        return false;
    }
    const size_t start = text.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        char a = text[start + i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

fs::path find_data_dir(const fs::path& root) {
    if (ends_with_ci(root.filename().string(), "_Data") && fs::is_directory(root)) {
        return root;
    }
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(root, ec)) {
        if (ec) break;
        if (entry.is_directory() && ends_with_ci(entry.path().filename().string(), "_Data")) {
            return entry.path();
        }
    }
    return {};
}

bool is_serialized_container_name(const std::string& name) {
    return name == "globalgamemanagers" || name == "globalgamemanagers.assets" ||
           ends_with_ci(name, ".assets") ||
           (name.rfind("level", 0) == 0 && name.find('.') == std::string::npos);
}

bool is_builtin_unity_resource_name(const std::string& name) {
    return name == "unity default resources" || name == "unity_builtin_extra";
}

} // namespace

Result<PlayerProbeReport> probe_player_directory(const std::string& path_utf8) {
    const fs::path input(path_utf8);
    std::error_code ec;
    if (!fs::exists(input, ec) || !fs::is_directory(input, ec)) {
        return Result<PlayerProbeReport>::fail(ErrorCode::NotFound,
                                               "Directory not found: " + path_utf8);
    }

    PlayerProbeReport report{};
    report.root_path = input.string();

    // Detect Android APK-extracted layout first.
    if (fs::is_directory(input / "assets" / "bin" / "Data", ec)) {
        report.platform = DetectedPlatform::Android;
        report.data_dir_path = (input / "assets" / "bin" / "Data").string();
        report.support = PlayerSupportStatus::UnsupportedPlatform;
        report.summary = "Detected Android Unity layout (not targeted in initial phase).";
        return Result<PlayerProbeReport>::ok(std::move(report));
    }

    const fs::path data_dir = find_data_dir(input);
    const fs::path game_root = data_dir.empty() ? input : data_dir.parent_path();

    if (!data_dir.empty()) {
        report.data_dir_path = data_dir.string();
    }

    // Check Windows indicators.
    if (fs::exists(game_root / "UnityPlayer.dll", ec)) {
        report.platform = DetectedPlatform::Windows;
        report.pointer_bits = probe_pe_bits(game_root / "UnityPlayer.dll");
    }
    if (fs::exists(game_root / "GameAssembly.dll", ec)) {
        report.platform = DetectedPlatform::Windows;
        report.scripting_backend = DetectedScriptingBackend::Il2Cpp;
        if (report.pointer_bits == 0) {
            report.pointer_bits = probe_pe_bits(game_root / "GameAssembly.dll");
        }
    }
    if (report.pointer_bits == 0 && !game_root.empty()) {
        for (const auto& entry : fs::directory_iterator(game_root, ec)) {
            if (ec) break;
            if (entry.is_regular_file() && ends_with_ci(entry.path().filename().string(), ".exe")) {
                const uint32_t bits = probe_pe_bits(entry.path());
                if (bits != 0) {
                    report.platform = DetectedPlatform::Windows;
                    report.pointer_bits = bits;
                    break;
                }
            }
        }
    }

    if (!data_dir.empty()) {
        const fs::path managed_dir = data_dir / "Managed";
        if (fs::is_directory(managed_dir, ec)) {
            for (const auto& entry : fs::directory_iterator(managed_dir, ec)) {
                if (ec) break;
                if (entry.is_regular_file() &&
                    ends_with_ci(entry.path().filename().string(), ".dll")) {
                    report.managed_dll_names.push_back(entry.path().filename().string());
                }
            }
            std::sort(report.managed_dll_names.begin(), report.managed_dll_names.end());
            if (!report.managed_dll_names.empty() &&
                report.scripting_backend == DetectedScriptingBackend::Unknown) {
                report.scripting_backend = DetectedScriptingBackend::Mono;
            }
        }

        const fs::path metadata_path = data_dir / "il2cpp_data" / "Metadata" / "global-metadata.dat";
        report.has_global_metadata = fs::is_regular_file(metadata_path, ec);
        if (report.has_global_metadata &&
            report.scripting_backend == DetectedScriptingBackend::Unknown) {
            report.scripting_backend = DetectedScriptingBackend::Il2Cpp;
        }

        const fs::path unity3d_path = data_dir / "data.unity3d";
        report.has_data_unity3d = fs::is_regular_file(unity3d_path, ec);
        report.has_mono_bleeding_edge = fs::is_directory(game_root / "MonoBleedingEdge", ec);
        report.has_mono_dir = fs::is_directory(game_root / "Mono", ec);

        // Read app.info (line 1: company, line 2: product).
        const fs::path app_info = data_dir / "app.info";
        if (fs::is_regular_file(app_info, ec)) {
            std::ifstream ifs(app_info);
            std::getline(ifs, report.company_name);
            std::getline(ifs, report.product_name);
            while (!report.company_name.empty() && report.company_name.back() == '\r') {
                report.company_name.pop_back();
            }
            while (!report.product_name.empty() && report.product_name.back() == '\r') {
                report.product_name.pop_back();
            }
        }

        // Enumerate native plugins under Plugins/.
        const fs::path plugins_dir = data_dir / "Plugins";
        if (fs::is_directory(plugins_dir, ec)) {
            for (const auto& entry : fs::recursive_directory_iterator(plugins_dir, ec)) {
                if (ec) break;
                if (entry.is_regular_file()) {
                    const std::string name = entry.path().filename().string();
                    if (ends_with_ci(name, ".dll") || ends_with_ci(name, ".so") ||
                        ends_with_ci(name, ".dylib")) {
                        report.native_plugin_names.push_back(
                            fs::relative(entry.path(), plugins_dir, ec).generic_string());
                    }
                }
            }
            std::sort(report.native_plugin_names.begin(), report.native_plugin_names.end());
        }

        // Enumerate top-level serialized asset containers.
        for (const auto& entry : fs::directory_iterator(data_dir, ec)) {
            if (ec) break;
            if (!entry.is_regular_file()) continue;
            const std::string name = entry.path().filename().string();
            if (is_serialized_container_name(name)) {
                report.serialized_asset_files.push_back(name);
            }
        }

        if (report.has_data_unity3d) {
            if (auto dir_r = AssetBundleDirectory::parse_file(unity3d_path.string()); dir_r) {
                report.unity_version = dir_r.value().header.engine_version;
                for (const auto& node : dir_r.value().nodes) {
                    const std::string base = fs::path(node.path).filename().string();
                    if (!is_builtin_unity_resource_name(base) &&
                        is_serialized_container_name(base)) {
                        report.serialized_asset_files.push_back(base);
                    }
                }
            } else if (auto hdr = AssetBundleHeader::probe_file(unity3d_path.string()); hdr) {
                report.unity_version = hdr.value().engine_version;
            }
        }
        std::sort(report.serialized_asset_files.begin(), report.serialized_asset_files.end());
        report.serialized_asset_files.erase(
            std::unique(report.serialized_asset_files.begin(),
                        report.serialized_asset_files.end()),
            report.serialized_asset_files.end());
        if (!report.unity_version.is_valid()) {
            const fs::path ggm = data_dir / "globalgamemanagers";
            if (fs::is_regular_file(ggm, ec)) {
                if (auto sf = SerializedFile::parse_file(ggm.string()); sf) {
                    report.unity_version = sf.value().unity_version;
                }
            }
        }
    }

    if (report.platform == DetectedPlatform::Unknown || report.data_dir_path.empty()) {
        report.support = PlayerSupportStatus::IncompleteLayout;
        report.summary = "Incomplete or unrecognized Unity player layout.";
    } else if (report.platform != DetectedPlatform::Windows) {
        report.support = PlayerSupportStatus::UnsupportedPlatform;
        report.summary = "Only Windows 64-bit Unity builds are targeted initially.";
    } else if (report.pointer_bits == 32 &&
               report.scripting_backend != DetectedScriptingBackend::Mono) {
        report.support = PlayerSupportStatus::UnsupportedArchitecture;
        report.summary = "32-bit Windows non-Mono Unity builds are unsupported.";
    } else if (report.scripting_backend == DetectedScriptingBackend::Il2Cpp) {
        report.support = PlayerSupportStatus::UnsupportedScriptingBackend;
        report.summary =
            "Windows 64-bit IL2CPP detected (requires future Blink + il2cpp shim backend).";
    } else if (report.scripting_backend == DetectedScriptingBackend::Mono) {
        if (report.pointer_bits == 64u) {
            report.support = PlayerSupportStatus::SupportedTarget;
            report.summary = "Windows 64-bit Mono target detected.";
        } else if (report.pointer_bits == 32u) {
            report.support = PlayerSupportStatus::SupportedTarget;
            report.summary = (report.has_mono_dir && !report.has_mono_bleeding_edge)
                                 ? "Windows 32-bit Mono target detected (legacy Mono/ layout)."
                                 : "Windows 32-bit Mono target detected.";
        } else {
            report.support = PlayerSupportStatus::IncompleteLayout;
            report.summary = "Windows Mono target detected, but PE architecture could not be verified.";
        }
    } else {
        report.support = PlayerSupportStatus::IncompleteLayout;
        report.summary = "Could not determine scripting backend.";
    }

    return Result<PlayerProbeReport>::ok(std::move(report));
}

bool is_serialized_container_name(const std::string& name) {
    return name == "globalgamemanagers" || name == "globalgamemanagers.assets" ||
           ends_with_ci(name, ".assets") ||
           (name.rfind("level", 0) == 0 && name.find('.') == std::string::npos);
}

bool is_builtin_unity_resource_name(const std::string& name) {
    return name == "unity default resources" || name == "unity_builtin_extra";
}

} // namespace proscenia
