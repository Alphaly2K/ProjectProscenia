#pragma once

#include "proscenia/core/result.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace proscenia {

// Public Unity RuntimeInitializeLoadType enum values used in RuntimeInitializeOnLoads.json.
enum class RuntimeInitLoadType : int32_t {
    AfterSceneLoad = 0,
    BeforeSceneLoad = 1,
    AfterAssembliesLoaded = 2,
    BeforeSplashScreen = 3,
    SubsystemRegistration = 4,
};

struct RuntimeInitEntry {
    std::string assembly_name;
    std::string namespace_name;
    std::string class_name;
    std::string method_name;
    int32_t load_type = 0;
    bool is_unity_class = false;
};

struct ScriptingAssembliesManifest {
    std::vector<std::string> names;
    std::vector<int32_t> types;
};

[[nodiscard]] Result<std::vector<RuntimeInitEntry>> parse_runtime_initialize_on_loads(
    std::string_view json_text);
[[nodiscard]] Result<std::vector<RuntimeInitEntry>> load_runtime_initialize_on_loads(
    const std::string& path_utf8);

[[nodiscard]] Result<ScriptingAssembliesManifest> parse_scripting_assemblies(
    std::string_view json_text);
[[nodiscard]] Result<ScriptingAssembliesManifest> load_scripting_assemblies(
    const std::string& path_utf8);

[[nodiscard]] const char* runtime_init_load_type_name(int32_t load_type) noexcept;

} // namespace proscenia
