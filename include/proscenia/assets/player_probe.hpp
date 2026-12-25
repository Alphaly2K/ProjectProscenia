#pragma once

#include "proscenia/assets/unity_version.hpp"
#include "proscenia/core/result.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace proscenia {

enum class DetectedPlatform {
    Unknown,
    Windows,
    Android,
    MacOS,
    Linux,
};

enum class DetectedScriptingBackend {
    Unknown,
    Mono,
    Il2Cpp,
};

enum class PlayerSupportStatus {
    SupportedTarget,
    UnsupportedPlatform,
    UnsupportedArchitecture,
    UnsupportedScriptingBackend,
    IncompleteLayout,
};

struct PlayerProbeReport {
    std::string root_path;
    std::string data_dir_path;
    std::string game_assembly_path; // Optional path to GameAssembly.{dylib,dll,so} for IL2CPP.
    DetectedPlatform platform = DetectedPlatform::Unknown;
    DetectedScriptingBackend scripting_backend = DetectedScriptingBackend::Unknown;
    uint32_t pointer_bits = 0; // 32, 64, or 0 if unknown
    bool has_data_unity3d = false;
    bool has_global_metadata = false;
    bool has_mono_bleeding_edge = false;
    bool has_mono_dir = false;
    std::string company_name;
    std::string product_name;
    std::vector<std::string> managed_dll_names;
    std::vector<std::string> native_plugin_names;
    std::vector<std::string> serialized_asset_files;
    UnityVersion unity_version;
    PlayerSupportStatus support = PlayerSupportStatus::IncompleteLayout;
    std::string summary;
};

// Inspects a Unity game root folder or *_Data directory without executing guest code.
[[nodiscard]] Result<PlayerProbeReport> probe_player_directory(const std::string& path_utf8);

} // namespace proscenia
