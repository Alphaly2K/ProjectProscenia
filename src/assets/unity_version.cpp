#include "proscenia/assets/unity_version.hpp"

#include <cctype>
#include <limits>

namespace proscenia {

namespace {
bool parse_uint(std::string_view text, size_t& pos, uint32_t& out) noexcept {
    if (pos >= text.size() || !std::isdigit(static_cast<unsigned char>(text[pos]))) {
        return false;
    }
    uint64_t val = 0;
    while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos]))) {
        val = val * 10u + static_cast<uint64_t>(text[pos] - '0');
        if (val > std::numeric_limits<uint32_t>::max()) {
            return false;
        }
        ++pos;
    }
    out = static_cast<uint32_t>(val);
    return true;
}
} // namespace

Result<UnityVersion> UnityVersion::parse(std::string_view text) {
    if (text.empty()) {
        return Result<UnityVersion>::fail(ErrorCode::FormatError, "Empty Unity version string");
    }

    UnityVersion ver{};
    ver.raw = std::string(text);

    size_t pos = 0;
    if (!parse_uint(text, pos, ver.major) || pos >= text.size() || text[pos] != '.') {
        return Result<UnityVersion>::fail(ErrorCode::FormatError,
                                          "Invalid Unity version major component: " + ver.raw);
    }
    ++pos;
    if (!parse_uint(text, pos, ver.minor) || pos >= text.size() || text[pos] != '.') {
        return Result<UnityVersion>::fail(ErrorCode::FormatError,
                                          "Invalid Unity version minor component: " + ver.raw);
    }
    ++pos;
    if (!parse_uint(text, pos, ver.patch)) {
        return Result<UnityVersion>::fail(ErrorCode::FormatError,
                                          "Invalid Unity version patch component: " + ver.raw);
    }

    if (pos < text.size() && std::isalpha(static_cast<unsigned char>(text[pos]))) {
        ver.release_type = text[pos];
        ++pos;
        if (pos < text.size()) {
            if (!parse_uint(text, pos, ver.build)) {
                return Result<UnityVersion>::fail(
                    ErrorCode::FormatError, "Invalid Unity version build component: " + ver.raw);
            }
        }
    }

    return Result<UnityVersion>::ok(std::move(ver));
}

std::string UnityVersion::line_key() const {
    return std::to_string(major) + "." + std::to_string(minor);
}

} // namespace proscenia
