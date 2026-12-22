#pragma once

#include "proscenia/core/result.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace proscenia {

struct ClrAssemblyRef {
    std::string name;
    uint16_t major = 0;
    uint16_t minor = 0;
    uint16_t build = 0;
    uint16_t revision = 0;
};

struct ClrPInvokeImport {
    std::string module_name;
    std::string entry_name;
    uint16_t mapping_flags = 0;
};

struct ClrMetadataReport {
    bool is_pe64 = false;
    std::string runtime_version; // e.g. "v4.0.30319"
    std::string assembly_name;
    uint32_t type_def_count = 0;
    uint32_t method_def_count = 0;
    uint32_t internal_call_method_count = 0;
    std::vector<ClrAssemblyRef> assembly_refs;
    std::vector<std::string> module_refs;
    std::vector<ClrPInvokeImport> pinvokes;
};

// Lightweight zero-dependency ECMA-335 PE/CLI metadata probe (read-only).
// Used to audit target framework, AssemblyRefs, P/Invoke imports, and InternalCall counts.
[[nodiscard]] Result<ClrMetadataReport> probe_clr_assembly(std::span<const uint8_t> bytes);
[[nodiscard]] Result<ClrMetadataReport> probe_clr_assembly_file(const std::string& path_utf8);

} // namespace proscenia
