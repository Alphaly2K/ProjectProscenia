#pragma once

#include "proscenia/core/result.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace proscenia {

// Parsed representation of Unity engine version strings (e.g. "2022.3.62f3", "6000.0.85f2").
struct UnityVersion {
    uint32_t major = 0;
    uint32_t minor = 0;
    uint32_t patch = 0;
    char release_type = 'f'; // 'a', 'b', 'f', 'p', 'c', etc.
    uint32_t build = 0;
    std::string raw;

    [[nodiscard]] static Result<UnityVersion> parse(std::string_view text);
    [[nodiscard]] std::string line_key() const; // e.g. "2022.3", "6000.0"
    [[nodiscard]] bool is_valid() const noexcept { return major > 0; }
};

} // namespace proscenia
