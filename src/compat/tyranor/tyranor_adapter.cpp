#include "proscenia/compat/tyranor_adapter.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>
#include <unordered_set>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace proscenia::tyranor {

namespace {

// ---------------------------------------------------------------------------
// Minimal strict UTF-8 / UTF-16 helpers (zero external dependencies)
// ---------------------------------------------------------------------------

struct Utf16CheckResult {
    bool valid = false;
    bool has_disallowed_control = false;
    size_t utf16_units = 0;
};

Utf16CheckResult inspect_utf8_text(std::string_view s, bool reject_line_controls) noexcept {
    Utf16CheckResult res{};
    size_t i = 0;
    while (i < s.size()) {
        const uint8_t b0 = static_cast<uint8_t>(s[i]);
        uint32_t cp = 0;
        size_t len = 0;
        if (b0 < 0x80u) {
            cp = b0;
            len = 1;
        } else if ((b0 & 0xE0u) == 0xC0u) {
            if (i + 1 >= s.size()) return res;
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
            if ((b1 & 0xC0u) != 0x80u) return res;
            cp = (static_cast<uint32_t>(b0 & 0x1Fu) << 6) | static_cast<uint32_t>(b1 & 0x3Fu);
            if (cp < 0x80u) return res;
            len = 2;
        } else if ((b0 & 0xF0u) == 0xE0u) {
            if (i + 2 >= s.size()) return res;
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
            const uint8_t b2 = static_cast<uint8_t>(s[i + 2]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return res;
            cp = (static_cast<uint32_t>(b0 & 0x0Fu) << 12) |
                 (static_cast<uint32_t>(b1 & 0x3Fu) << 6) | static_cast<uint32_t>(b2 & 0x3Fu);
            if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) return res;
            len = 3;
        } else if ((b0 & 0xF8u) == 0xF0u) {
            if (i + 3 >= s.size()) return res;
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1]);
            const uint8_t b2 = static_cast<uint8_t>(s[i + 2]);
            const uint8_t b3 = static_cast<uint8_t>(s[i + 3]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) {
                return res;
            }
            cp = (static_cast<uint32_t>(b0 & 0x07u) << 18) |
                 (static_cast<uint32_t>(b1 & 0x3Fu) << 12) |
                 (static_cast<uint32_t>(b2 & 0x3Fu) << 6) | static_cast<uint32_t>(b3 & 0x3Fu);
            if (cp < 0x10000u || cp > 0x10FFFFu) return res;
            len = 4;
        } else {
            return res;
        }

        if (cp <= 0x1Fu || (cp >= 0x7Fu && cp <= 0x9Fu)) {
            res.has_disallowed_control = true;
        }
        if (reject_line_controls && (cp == 0x2028u || cp == 0x2029u)) {
            res.has_disallowed_control = true;
        }
        res.utf16_units += (cp >= 0x10000u) ? 2u : 1u;
        i += len;
    }
    res.valid = true;
    return res;
}

void append_utf8_codepoint(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

void append_json_escaped(std::string& out, std::string_view s) {
    out.push_back('"');
    for (const char ch : s) {
        const uint8_t c = static_cast<uint8_t>(ch);
        switch (ch) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20u) {
                char buf[8] = {};
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                out += buf;
            } else {
                out.push_back(ch);
            }
            break;
        }
    }
    out.push_back('"');
}

// ---------------------------------------------------------------------------
// Minimal strict RFC 8259 JSON parser (distinguishes integers from floats)
// ---------------------------------------------------------------------------

struct JsonValue {
    enum class Kind {
        Null,
        Bool,
        Integer,
        Number,
        String,
        Array,
        Object,
    };

    Kind kind = Kind::Null;
    bool bool_val = false;
    int64_t int_val = 0;
    std::string str_val;
    std::vector<JsonValue> arr_val;
    std::map<std::string, JsonValue> obj_val;

    const JsonValue* find(std::string_view key) const noexcept {
        if (kind != Kind::Object) return nullptr;
        const auto it = obj_val.find(std::string(key));
        return it == obj_val.end() ? nullptr : &it->second;
    }
};

class JsonParser {
public:
    explicit JsonParser(std::string_view src) : src_(src) {}

    bool parse(JsonValue& out, std::string& err) {
        skip_ws();
        if (!parse_value(out, 0, err)) {
            return false;
        }
        skip_ws();
        if (pos_ != src_.size()) {
            err = "trailing characters after JSON root";
            return false;
        }
        return true;
    }

private:
    static constexpr int kMaxDepth = 32;

    void skip_ws() noexcept {
        while (pos_ < src_.size()) {
            const char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool parse_value(JsonValue& out, int depth, std::string& err) {
        if (depth > kMaxDepth) {
            err = "JSON nesting depth exceeded";
            return false;
        }
        if (pos_ >= src_.size()) {
            err = "unexpected end of JSON";
            return false;
        }
        const char c = src_[pos_];
        if (c == '{') return parse_object(out, depth + 1, err);
        if (c == '[') return parse_array(out, depth + 1, err);
        if (c == '"') {
            out.kind = JsonValue::Kind::String;
            return parse_string(out.str_val, err);
        }
        if (c == 't') {
            if (src_.substr(pos_, 4) == "true") {
                pos_ += 4;
                out.kind = JsonValue::Kind::Bool;
                out.bool_val = true;
                return true;
            }
            err = "invalid literal";
            return false;
        }
        if (c == 'f') {
            if (src_.substr(pos_, 5) == "false") {
                pos_ += 5;
                out.kind = JsonValue::Kind::Bool;
                out.bool_val = false;
                return true;
            }
            err = "invalid literal";
            return false;
        }
        if (c == 'n') {
            if (src_.substr(pos_, 4) == "null") {
                pos_ += 4;
                out.kind = JsonValue::Kind::Null;
                return true;
            }
            err = "invalid literal";
            return false;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            return parse_number(out, err);
        }
        err = "unexpected character in JSON";
        return false;
    }

    bool parse_object(JsonValue& out, int depth, std::string& err) {
        out.kind = JsonValue::Kind::Object;
        ++pos_; // '{'
        skip_ws();
        if (pos_ < src_.size() && src_[pos_] == '}') {
            ++pos_;
            return true;
        }
        for (;;) {
            skip_ws();
            if (pos_ >= src_.size() || src_[pos_] != '"') {
                err = "expected object key string";
                return false;
            }
            std::string key;
            if (!parse_string(key, err)) return false;
            skip_ws();
            if (pos_ >= src_.size() || src_[pos_] != ':') {
                err = "expected ':' after object key";
                return false;
            }
            ++pos_;
            skip_ws();
            JsonValue val;
            if (!parse_value(val, depth, err)) return false;
            // Reject overwrite surprise by keeping the last RFC 8259 member only via insert_or_assign.
            out.obj_val.insert_or_assign(std::move(key), std::move(val));
            skip_ws();
            if (pos_ >= src_.size()) {
                err = "unterminated JSON object";
                return false;
            }
            if (src_[pos_] == '}') {
                ++pos_;
                return true;
            }
            if (src_[pos_] != ',') {
                err = "expected ',' or '}' in JSON object";
                return false;
            }
            ++pos_;
        }
    }

    bool parse_array(JsonValue& out, int depth, std::string& err) {
        out.kind = JsonValue::Kind::Array;
        ++pos_; // '['
        skip_ws();
        if (pos_ < src_.size() && src_[pos_] == ']') {
            ++pos_;
            return true;
        }
        for (;;) {
            skip_ws();
            JsonValue elem;
            if (!parse_value(elem, depth, err)) return false;
            out.arr_val.push_back(std::move(elem));
            skip_ws();
            if (pos_ >= src_.size()) {
                err = "unterminated JSON array";
                return false;
            }
            if (src_[pos_] == ']') {
                ++pos_;
                return true;
            }
            if (src_[pos_] != ',') {
                err = "expected ',' or ']' in JSON array";
                return false;
            }
            ++pos_;
        }
    }

    bool parse_hex4(uint32_t& out) noexcept {
        if (pos_ + 4 > src_.size()) return false;
        uint32_t val = 0;
        for (size_t i = 0; i < 4; ++i) {
            const char c = src_[pos_++];
            val <<= 4;
            if (c >= '0' && c <= '9') {
                val |= static_cast<uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                val |= static_cast<uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                val |= static_cast<uint32_t>(c - 'A' + 10);
            } else {
                return false;
            }
        }
        out = val;
        return true;
    }

    bool parse_string(std::string& out, std::string& err) {
        out.clear();
        ++pos_; // '"'
        while (pos_ < src_.size()) {
            const uint8_t b = static_cast<uint8_t>(src_[pos_++]);
            if (b == '"') {
                const auto check = inspect_utf8_text(out, false);
                if (!check.valid) {
                    err = "invalid UTF-8 sequence in JSON string";
                    return false;
                }
                return true;
            }
            if (b < 0x20u) {
                err = "unescaped control character in JSON string";
                return false;
            }
            if (b != '\\') {
                out.push_back(static_cast<char>(b));
                continue;
            }
            if (pos_ >= src_.size()) {
                err = "unterminated escape sequence";
                return false;
            }
            const char esc = src_[pos_++];
            switch (esc) {
            case '"':
            case '\\':
            case '/':
                out.push_back(esc);
                break;
            case 'b':
                out.push_back('\b');
                break;
            case 'f':
                out.push_back('\f');
                break;
            case 'n':
                out.push_back('\n');
                break;
            case 'r':
                out.push_back('\r');
                break;
            case 't':
                out.push_back('\t');
                break;
            case 'u': {
                uint32_t u1 = 0;
                if (!parse_hex4(u1)) {
                    err = "invalid \\u escape";
                    return false;
                }
                if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
                    if (pos_ + 2 > src_.size() || src_[pos_] != '\\' || src_[pos_ + 1] != 'u') {
                        err = "lone high surrogate in JSON string";
                        return false;
                    }
                    pos_ += 2;
                    uint32_t u2 = 0;
                    if (!parse_hex4(u2) || u2 < 0xDC00u || u2 > 0xDFFFu) {
                        err = "invalid low surrogate in JSON string";
                        return false;
                    }
                    const uint32_t cp =
                        0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u));
                    append_utf8_codepoint(out, cp);
                } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
                    err = "lone low surrogate in JSON string";
                    return false;
                } else {
                    append_utf8_codepoint(out, u1);
                }
                break;
            }
            default:
                err = "invalid escape character";
                return false;
            }
        }
        err = "unterminated JSON string";
        return false;
    }

    bool parse_number(JsonValue& out, std::string& err) {
        const size_t start = pos_;
        bool neg = false;
        if (src_[pos_] == '-') {
            neg = true;
            ++pos_;
        }
        if (pos_ >= src_.size()) {
            err = "incomplete JSON number";
            return false;
        }
        if (src_[pos_] == '0') {
            ++pos_;
            if (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                err = "leading zero in JSON number";
                return false;
            }
        } else if (src_[pos_] >= '1' && src_[pos_] <= '9') {
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                ++pos_;
            }
        } else {
            err = "invalid JSON number";
            return false;
        }

        bool is_float = false;
        if (pos_ < src_.size() && src_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                err = "invalid fractional JSON number";
                return false;
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                ++pos_;
            }
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) {
                ++pos_;
            }
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                err = "invalid exponent in JSON number";
                return false;
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                ++pos_;
            }
        }

        if (is_float) {
            out.kind = JsonValue::Kind::Number;
            return true;
        }

        const std::string_view token = src_.substr(start, pos_ - start);
        const size_t digits_start = neg ? 1u : 0u;
        uint64_t mag = 0;
        const uint64_t limit =
            neg ? (static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1u)
                : static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
        for (size_t i = digits_start; i < token.size(); ++i) {
            const uint64_t d = static_cast<uint64_t>(token[i] - '0');
            if (mag > (limit - d) / 10u) {
                out.kind = JsonValue::Kind::Number; // Out of int64 range.
                return true;
            }
            mag = mag * 10u + d;
        }
        out.kind = JsonValue::Kind::Integer;
        if (!neg) {
            out.int_val = static_cast<int64_t>(mag);
        } else if (mag == static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1u) {
            out.int_val = std::numeric_limits<int64_t>::min();
        } else {
            out.int_val = -static_cast<int64_t>(mag);
        }
        return true;
    }

    std::string_view src_;
    size_t pos_ = 0;
};

// ---------------------------------------------------------------------------
// Schema validation helpers matching Tyranor-Next integration guide v1
// ---------------------------------------------------------------------------

bool is_valid_key(std::string_view key) noexcept {
    if (key.empty() || key.size() > 64u) return false;
    const char first = key[0];
    if (!((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z'))) return false;
    for (size_t i = 1; i < key.size(); ++i) {
        const char c = key[i];
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '_';
        if (!ok) return false;
    }
    return true;
}

bool is_valid_title_or_desc(std::string_view s, size_t min_units, size_t max_units) noexcept {
    const auto check = inspect_utf8_text(s, true);
    if (!check.valid || check.has_disallowed_control) return false;
    return check.utf16_units >= min_units && check.utf16_units <= max_units;
}

bool is_valid_int32(const JsonValue& v, int32_t& out) noexcept {
    if (v.kind != JsonValue::Kind::Integer) return false;
    if (v.int_val < std::numeric_limits<int32_t>::min() ||
        v.int_val > std::numeric_limits<int32_t>::max()) {
        return false;
    }
    out = static_cast<int32_t>(v.int_val);
    return true;
}

bool is_valid_extension(std::string_view ext) noexcept {
    if (ext.size() < 2u || ext.size() > 16u || ext[0] != '.') return false;
    if (ext.find('/') != std::string_view::npos || ext.find('\\') != std::string_view::npos ||
        ext.find('*') != std::string_view::npos || ext.find('?') != std::string_view::npos) {
        return false;
    }
    const auto check = inspect_utf8_text(ext, true);
    return check.valid && !check.has_disallowed_control;
}

bool is_valid_marker(std::string_view marker) noexcept {
    if (marker.empty() || marker.size() > 256u) return false;
    if (marker[0] == '/' || marker.back() == '/') return false;
    if (marker.find('\\') != std::string_view::npos) return false;
    if (marker.find("**") != std::string_view::npos) return false;
    const auto check = inspect_utf8_text(marker, true);
    if (!check.valid || check.has_disallowed_control) return false;

    const size_t slash = marker.find('/');
    if (slash != std::string_view::npos) {
        // At most one '/' allowed; intermediate segment must be literal.
        if (marker.find('/', slash + 1u) != std::string_view::npos) return false;
        const std::string_view dir = marker.substr(0, slash);
        const std::string_view leaf = marker.substr(slash + 1u);
        if (dir.empty() || dir == "." || dir == ".." ||
            dir.find('*') != std::string_view::npos || dir.find('?') != std::string_view::npos) {
            return false;
        }
        if (leaf.empty() || leaf == "." || leaf == "..") return false;
        bool has_literal = false;
        for (const char c : leaf) {
            if (c != '*' && c != '?') {
                has_literal = true;
                break;
            }
        }
        return has_literal;
    }

    if (marker == "." || marker == "..") return false;
    bool has_literal = false;
    for (const char c : marker) {
        if (c != '*' && c != '?') {
            has_literal = true;
            break;
        }
    }
    return has_literal;
}

void push_warning(std::vector<std::string>* warnings, const std::string& msg) {
    if (warnings) {
        warnings->push_back(msg);
    }
}

bool read_int_setting(const JsonValue& values, std::string_view key, int32_t min_v, int32_t max_v,
                      int32_t& target, std::vector<std::string>* warnings) {
    const JsonValue* v = values.find(key);
    if (!v) return false;
    int32_t parsed = 0;
    if (!is_valid_int32(*v, parsed) || parsed < min_v || parsed > max_v) {
        push_warning(warnings, "Ignoring invalid integer setting: " + std::string(key));
        return false;
    }
    target = parsed;
    return true;
}

bool read_bool_setting(const JsonValue& values, std::string_view key, bool& target,
                       std::vector<std::string>* warnings) {
    const JsonValue* v = values.find(key);
    if (!v) return false;
    if (v->kind != JsonValue::Kind::Bool) {
        push_warning(warnings, "Ignoring invalid boolean setting: " + std::string(key));
        return false;
    }
    target = v->bool_val;
    return true;
}

bool read_folder_setting(const JsonValue& values, std::string_view key, std::string& target,
                         std::vector<std::string>* warnings) {
    const JsonValue* v = values.find(key);
    if (!v) return false;
    if (v->kind != JsonValue::Kind::String || !is_valid_absolute_folder_setting(v->str_val)) {
        push_warning(warnings, "Ignoring invalid folder setting: " + std::string(key));
        return false;
    }
    target = v->str_val;
    return true;
}

bool validate_setting_field(const JsonValue& item, std::string& out_key, size_t& budget_bytes,
                            std::string& err) {
    if (item.kind != JsonValue::Kind::Object) {
        err = "setting item must be an object";
        return false;
    }
    const auto* key_v = item.find("key");
    const auto* type_v = item.find("type");
    const auto* title_v = item.find("title");
    const auto* default_v = item.find("default");
    if (!key_v || key_v->kind != JsonValue::Kind::String || !is_valid_key(key_v->str_val)) {
        err = "invalid setting key";
        return false;
    }
    if (!type_v || type_v->kind != JsonValue::Kind::String) {
        err = "missing setting type for " + key_v->str_val;
        return false;
    }
    if (!title_v || title_v->kind != JsonValue::Kind::String ||
        !is_valid_title_or_desc(title_v->str_val, 1u, 128u)) {
        err = "invalid setting title for " + key_v->str_val;
        return false;
    }
    if (const auto* desc_v = item.find("description"); desc_v != nullptr) {
        if (desc_v->kind != JsonValue::Kind::String ||
            !is_valid_title_or_desc(desc_v->str_val, 0u, 512u)) {
            err = "invalid setting description for " + key_v->str_val;
            return false;
        }
    }
    if (!default_v) {
        err = "missing setting default for " + key_v->str_val;
        return false;
    }

    const std::string_view type = type_v->str_val;
    size_t max_val_bytes = 0;
    if (type == "boolean") {
        if (default_v->kind != JsonValue::Kind::Bool) {
            err = "boolean default must be boolean for " + key_v->str_val;
            return false;
        }
        max_val_bytes = 5u;
    } else if (type == "integer") {
        int32_t min_v = 0;
        int32_t max_v = 0;
        int32_t def_v = 0;
        const auto* min_j = item.find("min");
        const auto* max_j = item.find("max");
        if (!min_j || !max_j || !is_valid_int32(*min_j, min_v) || !is_valid_int32(*max_j, max_v) ||
            !is_valid_int32(*default_v, def_v) || min_v > max_v || def_v < min_v || def_v > max_v) {
            err = "invalid integer bounds/default for " + key_v->str_val;
            return false;
        }
        max_val_bytes = 11u;
    } else if (type == "text") {
        int32_t max_len = 256;
        if (const auto* ml_j = item.find("maxLength"); ml_j != nullptr) {
            if (!is_valid_int32(*ml_j, max_len) || max_len < 1 || max_len > 1024) {
                err = "invalid text maxLength for " + key_v->str_val;
                return false;
            }
        }
        if (default_v->kind != JsonValue::Kind::String ||
            !is_valid_title_or_desc(default_v->str_val, 0u, static_cast<size_t>(max_len))) {
            err = "invalid text default for " + key_v->str_val;
            return false;
        }
        max_val_bytes = static_cast<size_t>(max_len) * 6u + 2u;
    } else if (type == "enum") {
        const auto* opts = item.find("options");
        if (!opts || opts->kind != JsonValue::Kind::Array || opts->arr_val.empty() ||
            opts->arr_val.size() > 32u || default_v->kind != JsonValue::Kind::String) {
            err = "invalid enum options/default for " + key_v->str_val;
            return false;
        }
        std::unordered_set<std::string> seen_vals;
        size_t longest_val = 0;
        for (const auto& opt : opts->arr_val) {
            if (opt.kind != JsonValue::Kind::Object) {
                err = "enum option must be an object for " + key_v->str_val;
                return false;
            }
            const auto* ov = opt.find("value");
            const auto* ot = opt.find("title");
            if (!ov || ov->kind != JsonValue::Kind::String ||
                !is_valid_title_or_desc(ov->str_val, 1u, 64u) ||
                !ot || ot->kind != JsonValue::Kind::String ||
                !is_valid_title_or_desc(ot->str_val, 1u, 128u)) {
                err = "invalid enum option entry for " + key_v->str_val;
                return false;
            }
            if (!seen_vals.insert(ov->str_val).second) {
                err = "duplicate enum option value for " + key_v->str_val;
                return false;
            }
            longest_val = std::max(longest_val, ov->str_val.size());
        }
        if (seen_vals.find(default_v->str_val) == seen_vals.end()) {
            err = "enum default not in options for " + key_v->str_val;
            return false;
        }
        max_val_bytes = longest_val * 6u + 2u;
    } else if (type == "file" || type == "folder") {
        int32_t max_len = 1024;
        if (const auto* ml_j = item.find("maxLength"); ml_j != nullptr) {
            if (!is_valid_int32(*ml_j, max_len) || max_len < 1 || max_len > 4096) {
                err = "invalid path maxLength for " + key_v->str_val;
                return false;
            }
        }
        if (default_v->kind != JsonValue::Kind::String ||
            !is_valid_absolute_folder_setting(default_v->str_val, static_cast<size_t>(max_len))) {
            err = "invalid path default for " + key_v->str_val;
            return false;
        }
        max_val_bytes = static_cast<size_t>(max_len) * 6u + 2u;
    } else {
        err = "unsupported setting type '" + std::string(type) + "' for " + key_v->str_val;
        return false;
    }

    out_key = key_v->str_val;
    budget_bytes += out_key.size() + 4u + max_val_bytes;
    return true;
}

bool validate_playtime_record(const JsonValue& obj, PlaytimeRecord& out) {
    if (obj.kind != JsonValue::Kind::Object) return false;
    const auto* rid = obj.find("recordId");
    const auto* sid = obj.find("sessionId");
    const auto* dur = obj.find("durationMillis");
    const auto* ord = obj.find("sessionOrderMillis");
    const auto* ws = obj.find("wallStartedAtMillis");
    const auto* we = obj.find("endedAtMillis");
    const auto* days = obj.find("days");
    if (!rid || rid->kind != JsonValue::Kind::String || !is_valid_playtime_id(rid->str_val)) {
        return false;
    }
    if (!sid || sid->kind != JsonValue::Kind::String || !is_valid_playtime_id(sid->str_val)) {
        return false;
    }
    if (!dur || dur->kind != JsonValue::Kind::Integer || dur->int_val < 0 ||
        dur->int_val > kMaxSegmentDurationMillis) {
        return false;
    }
    if (!ord || ord->kind != JsonValue::Kind::Integer || ord->int_val < kMinWallMillis ||
        ord->int_val > kMaxWallMillis) {
        return false;
    }
    if (!ws || ws->kind != JsonValue::Kind::Integer || ws->int_val < kMinWallMillis ||
        ws->int_val > kMaxWallMillis) {
        return false;
    }
    if (!we || we->kind != JsonValue::Kind::Integer || we->int_val < kMinWallMillis ||
        we->int_val > kMaxWallMillis) {
        return false;
    }
    if (!days || days->kind != JsonValue::Kind::Array) {
        return false;
    }

    std::unordered_set<int64_t> seen_days;
    std::vector<PlaytimeDayEntry> parsed_days;
    parsed_days.reserve(days->arr_val.size());
    int64_t sum = 0;
    for (const auto& d : days->arr_val) {
        if (d.kind != JsonValue::Kind::Object) return false;
        const auto* ed = d.find("epochDay");
        const auto* ms = d.find("millis");
        if (!ed || ed->kind != JsonValue::Kind::Integer || ed->int_val < kMinEpochDay ||
            ed->int_val > kMaxEpochDay) {
            return false;
        }
        if (!ms || ms->kind != JsonValue::Kind::Integer || ms->int_val <= 0 ||
            ms->int_val > kMaxSegmentDurationMillis) {
            return false;
        }
        if (!seen_days.insert(ed->int_val).second) return false;
        if (sum > kMaxSegmentDurationMillis - ms->int_val) return false;
        sum += ms->int_val;
        parsed_days.push_back(PlaytimeDayEntry{ed->int_val, ms->int_val});
    }
    if (sum != dur->int_val) return false;

    out.record_id = rid->str_val;
    out.session_id = sid->str_val;
    out.duration_millis = dur->int_val;
    out.session_order_millis = ord->int_val;
    out.wall_started_at_millis = ws->int_val;
    out.ended_at_millis = we->int_val;
    out.days = std::move(parsed_days);
    return true;
}

std::string serialize_playtime_json(const std::vector<PlaytimeRecord>& records) {
    std::string out;
    out.reserve(256u + records.size() * 192u);
    out += "{\"version\":1,\"records\":[";
    for (size_t i = 0; i < records.size(); ++i) {
        if (i > 0) out.push_back(',');
        const auto& r = records[i];
        out += "{\"recordId\":";
        append_json_escaped(out, r.record_id);
        out += ",\"sessionId\":";
        append_json_escaped(out, r.session_id);
        out += ",\"durationMillis\":";
        out += std::to_string(r.duration_millis);
        out += ",\"sessionOrderMillis\":";
        out += std::to_string(r.session_order_millis);
        out += ",\"wallStartedAtMillis\":";
        out += std::to_string(r.wall_started_at_millis);
        out += ",\"endedAtMillis\":";
        out += std::to_string(r.ended_at_millis);
        out += ",\"days\":[";
        for (size_t j = 0; j < r.days.size(); ++j) {
            if (j > 0) out.push_back(',');
            out += "{\"epochDay\":";
            out += std::to_string(r.days[j].epoch_day);
            out += ",\"millis\":";
            out += std::to_string(r.days[j].millis);
            out.push_back('}');
        }
        out += "]}";
    }
    out += "]}\n";
    return out;
}

Result<void> write_file_atomic(const std::string& tmp_path, const std::string& final_path,
                               std::string_view payload) {
#if !defined(_WIN32)
    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return Result<void>::fail(ErrorCode::IoError,
                                  "Failed to open temp playtime file: " +
                                      std::string(std::strerror(errno)));
    }
    size_t written = 0;
    while (written < payload.size()) {
        const ssize_t n = ::write(fd, payload.data() + written, payload.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            const int err_no = errno;
            ::close(fd);
            ::unlink(tmp_path.c_str());
            return Result<void>::fail(ErrorCode::IoError,
                                      "Failed to write temp playtime file: " +
                                          std::string(std::strerror(err_no)));
        }
        written += static_cast<size_t>(n);
    }
    if (::fsync(fd) != 0) {
        const int err_no = errno;
        ::close(fd);
        ::unlink(tmp_path.c_str());
        return Result<void>::fail(ErrorCode::IoError,
                                  "Failed to fsync temp playtime file: " +
                                      std::string(std::strerror(err_no)));
    }
    if (::close(fd) != 0) {
        const int err_no = errno;
        ::unlink(tmp_path.c_str());
        return Result<void>::fail(ErrorCode::IoError,
                                  "Failed to close temp playtime file: " +
                                      std::string(std::strerror(err_no)));
    }
    if (::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
        const int err_no = errno;
        ::unlink(tmp_path.c_str());
        return Result<void>::fail(ErrorCode::IoError,
                                  "Failed to atomically replace playtime file: " +
                                      std::string(std::strerror(err_no)));
    }
    return Result<void>::ok();
#else
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            return Result<void>::fail(ErrorCode::IoError, "Failed to open temp playtime file");
        }
        ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        ofs.flush();
        if (!ofs) {
            return Result<void>::fail(ErrorCode::IoError, "Failed to write temp playtime file");
        }
    }
    std::error_code ec;
    fs::rename(tmp_path, final_path, ec);
    if (ec) {
        std::error_code rm_ec;
        fs::remove(tmp_path, rm_ec);
        return Result<void>::fail(ErrorCode::IoError,
                                  "Failed to replace playtime file: " + ec.message());
    }
    return Result<void>::ok();
#endif
}

const char* support_status_label(PlayerSupportStatus s) noexcept {
    switch (s) {
    case PlayerSupportStatus::SupportedTarget:
        return "SupportedTarget";
    case PlayerSupportStatus::UnsupportedPlatform:
        return "UnsupportedPlatform";
    case PlayerSupportStatus::UnsupportedArchitecture:
        return "UnsupportedArchitecture";
    case PlayerSupportStatus::UnsupportedScriptingBackend:
        return "UnsupportedScriptingBackend";
    case PlayerSupportStatus::IncompleteLayout:
        return "IncompleteLayout";
    }
    return "Unknown";
}

} // namespace

// ---------------------------------------------------------------------------
// Public utilities
// ---------------------------------------------------------------------------

int64_t days_from_civil(int64_t year, uint32_t month, uint32_t day) noexcept {
    // Howard Hinnant's civil-from-days inverse (exact proleptic Gregorian calendar).
    year -= (month <= 2u) ? 1 : 0;
    const int64_t era = (year >= 0 ? year : year - 399) / 400;
    const uint64_t yoe = static_cast<uint64_t>(year - era * 400);
    const uint64_t m = static_cast<uint64_t>(month);
    const uint64_t d = static_cast<uint64_t>(day);
    const uint64_t doy = (153u * (m > 2u ? m - 3u : m + 9u) + 2u) / 5u + d - 1u;
    const uint64_t doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097LL + static_cast<int64_t>(doe) - 719468LL;
}

int64_t current_wall_time_millis() noexcept {
    const auto now = std::chrono::system_clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
}

int64_t current_local_epoch_day() noexcept {
    const std::time_t now = std::time(nullptr);
    std::tm local_tm{};
#if defined(_WIN32)
    localtime_s(&local_tm, &now);
#else
    localtime_r(&now, &local_tm);
#endif
    return days_from_civil(static_cast<int64_t>(local_tm.tm_year) + 1900LL,
                           static_cast<uint32_t>(local_tm.tm_mon + 1),
                           static_cast<uint32_t>(local_tm.tm_mday));
}

bool is_valid_package_name(std::string_view package_name) noexcept {
    if (!package_name.starts_with(kPackagePrefix)) return false;
    const std::string_view suffix = package_name.substr(kPackagePrefix.size());
    if (suffix.empty()) return false;
    bool seg_start = true;
    for (const char c : suffix) {
        if (c == '.') {
            if (seg_start) return false;
            seg_start = true;
            continue;
        }
        const bool is_alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        const bool is_alnum = is_alpha || (c >= '0' && c <= '9') || c == '_';
        if (seg_start ? !is_alpha : !is_alnum) {
            return false;
        }
        seg_start = false;
    }
    return !seg_start;
}

bool is_valid_playtime_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 160u) return false;
    for (const char c : id) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

bool is_valid_absolute_folder_setting(std::string_view path, size_t max_utf16_units) noexcept {
    if (path.empty()) return true;
    if (path[0] != '/') return false;
    if (path.find('\\') != std::string_view::npos) return false;
    if (path.find("://") != std::string_view::npos) return false;
    const auto check = inspect_utf8_text(path, true);
    if (!check.valid || check.has_disallowed_control || check.utf16_units > max_utf16_units) {
        return false;
    }
    if (path == "/") return true;
    size_t pos = 1;
    while (pos <= path.size()) {
        const size_t slash = path.find('/', pos);
        const std::string_view seg =
            slash == std::string_view::npos ? path.substr(pos) : path.substr(pos, slash - pos);
        if (seg.empty() || seg == "." || seg == "..") {
            return false;
        }
        if (slash == std::string_view::npos) break;
        pos = slash + 1u;
    }
    return true;
}

TyranorSettings parse_settings_json(std::string_view json, std::vector<std::string>* warnings) {
    TyranorSettings defaults{};
    if (json.empty()) {
        return defaults;
    }
    if (json.size() > kMaxSettingsBytes) {
        push_warning(warnings, "Ignoring SETTINGS payload exceeding 48 KiB limit");
        return defaults;
    }

    JsonValue root;
    std::string err;
    JsonParser parser(json);
    if (!parser.parse(root, err) || root.kind != JsonValue::Kind::Object) {
        push_warning(warnings,
                     "Ignoring malformed SETTINGS JSON" + (err.empty() ? std::string{} : ": " + err));
        return defaults;
    }

    const auto* ver = root.find("version");
    if (!ver || ver->kind != JsonValue::Kind::Integer || ver->int_val != kProtocolVersion) {
        push_warning(warnings, "Ignoring SETTINGS payload with unsupported version");
        return defaults;
    }

    const auto* values = root.find("values");
    if (!values || values->kind != JsonValue::Kind::Object) {
        push_warning(warnings, "Ignoring SETTINGS payload without values object");
        return defaults;
    }

    (void)read_int_setting(*values, "width", 320, 3840, defaults.width, warnings);
    (void)read_int_setting(*values, "height", 240, 2160, defaults.height, warnings);
    (void)read_bool_setting(*values, "skip_splash", defaults.skip_splash, warnings);
    (void)read_bool_setting(*values, "silent", defaults.silent, warnings);
    (void)read_bool_setting(*values, "debug_trace", defaults.debug_trace, warnings);
    (void)read_bool_setting(*values, "forbid_jit", defaults.forbid_jit, warnings);
    if (!target_allows_jit()) defaults.forbid_jit = true;
    (void)read_folder_setting(*values, "bcl_dir", defaults.bcl_dir, warnings);
    return defaults;
}

Result<void> validate_manifest_json(std::string_view json) {
    if (json.empty() || json.size() > kMaxManifestBytes) {
        return Result<void>::fail(ErrorCode::FormatError,
                                  "tyranor_runtime.json must be non-empty and <= 64 KiB");
    }
    JsonValue root;
    std::string err;
    JsonParser parser(json);
    if (!parser.parse(root, err) || root.kind != JsonValue::Kind::Object) {
        return Result<void>::fail(ErrorCode::FormatError,
                                  "Invalid tyranor_runtime.json: " + err);
    }

    if (const auto* proto = root.find("protocol"); proto != nullptr) {
        int32_t v = 0;
        if (!is_valid_int32(*proto, v) || v != kProtocolVersion) {
            return Result<void>::fail(ErrorCode::FormatError,
                                      "Manifest protocol must be integer 1");
        }
    }

    if (const auto* label = root.find("label"); label != nullptr) {
        if (label->kind != JsonValue::Kind::String ||
            !is_valid_title_or_desc(label->str_val, 1u, 128u)) {
            return Result<void>::fail(ErrorCode::FormatError, "Invalid manifest label");
        }
    }

    if (const auto* scan = root.find("scan"); scan != nullptr) {
        if (scan->kind != JsonValue::Kind::Object) {
            return Result<void>::fail(ErrorCode::FormatError, "scan must be an object");
        }
        if (const auto* match = scan->find("match"); match != nullptr) {
            if (match->kind != JsonValue::Kind::String ||
                (match->str_val != "any" && match->str_val != "all")) {
                return Result<void>::fail(ErrorCode::FormatError,
                                          "scan.match must be 'any' or 'all'");
            }
        }
        size_t valid_patterns = 0;
        if (const auto* exts = scan->find("extensions"); exts != nullptr) {
            if (exts->kind != JsonValue::Kind::Array || exts->arr_val.size() > 32u) {
                return Result<void>::fail(ErrorCode::FormatError,
                                          "scan.extensions must be an array of <= 32 items");
            }
            for (const auto& e : exts->arr_val) {
                if (e.kind != JsonValue::Kind::String || !is_valid_extension(e.str_val)) {
                    return Result<void>::fail(ErrorCode::FormatError,
                                              "Invalid scan extension entry");
                }
                ++valid_patterns;
            }
        }
        if (const auto* markers = scan->find("markers"); markers != nullptr) {
            if (markers->kind != JsonValue::Kind::Array || markers->arr_val.size() > 64u) {
                return Result<void>::fail(ErrorCode::FormatError,
                                          "scan.markers must be an array of <= 64 items");
            }
            for (const auto& m : markers->arr_val) {
                if (m.kind != JsonValue::Kind::String || !is_valid_marker(m.str_val)) {
                    return Result<void>::fail(ErrorCode::FormatError,
                                              "Invalid scan marker entry");
                }
                ++valid_patterns;
            }
        }
        if (valid_patterns == 0u) {
            return Result<void>::fail(ErrorCode::FormatError,
                                      "scan must declare at least one extension or marker");
        }
    }

    if (const auto* settings = root.find("settings"); settings != nullptr) {
        if (settings->kind != JsonValue::Kind::Object) {
            return Result<void>::fail(ErrorCode::FormatError, "settings must be an object");
        }
        int32_t ver = 0;
        const auto* ver_j = settings->find("version");
        if (!ver_j || !is_valid_int32(*ver_j, ver) || ver != 1) {
            return Result<void>::fail(ErrorCode::FormatError,
                                      "settings.version must be integer 1");
        }
        const auto* items = settings->find("items");
        if (!items || items->kind != JsonValue::Kind::Array) {
            return Result<void>::fail(ErrorCode::FormatError, "settings.items must be an array");
        }
        size_t field_count = 0;
        size_t card_count = 0;
        size_t budget_bytes = 32u;
        std::unordered_set<std::string> field_keys;
        std::unordered_set<std::string> card_keys;
        for (const auto& item : items->arr_val) {
            if (item.kind != JsonValue::Kind::Object) {
                return Result<void>::fail(ErrorCode::FormatError,
                                          "settings.items entry must be an object");
            }
            const auto* type_j = item.find("type");
            if (type_j && type_j->kind == JsonValue::Kind::String && type_j->str_val == "card") {
                ++card_count;
                if (card_count > 16u) {
                    return Result<void>::fail(ErrorCode::FormatError,
                                              "settings exceeds 16 card limit");
                }
                const auto* ck = item.find("key");
                const auto* ct = item.find("title");
                const auto* children = item.find("items");
                if (!ck || ck->kind != JsonValue::Kind::String || !is_valid_key(ck->str_val) ||
                    !card_keys.insert(ck->str_val).second) {
                    return Result<void>::fail(ErrorCode::FormatError, "Invalid or duplicate card key");
                }
                if (!ct || ct->kind != JsonValue::Kind::String ||
                    !is_valid_title_or_desc(ct->str_val, 1u, 128u)) {
                    return Result<void>::fail(ErrorCode::FormatError, "Invalid card title");
                }
                if (const auto* cd = item.find("description"); cd != nullptr) {
                    if (cd->kind != JsonValue::Kind::String ||
                        !is_valid_title_or_desc(cd->str_val, 0u, 512u)) {
                        return Result<void>::fail(ErrorCode::FormatError,
                                                  "Invalid card description");
                    }
                }
                if (!children || children->kind != JsonValue::Kind::Array) {
                    return Result<void>::fail(ErrorCode::FormatError,
                                              "card.items must be an array");
                }
                for (const auto& child : children->arr_val) {
                    std::string fkey;
                    if (!validate_setting_field(child, fkey, budget_bytes, err)) {
                        return Result<void>::fail(ErrorCode::FormatError, err);
                    }
                    if (!field_keys.insert(fkey).second) {
                        return Result<void>::fail(ErrorCode::FormatError,
                                                  "Duplicate setting key: " + fkey);
                    }
                    ++field_count;
                    if (field_count > 32u) {
                        return Result<void>::fail(ErrorCode::FormatError,
                                                  "settings exceeds 32 field limit");
                    }
                }
            } else {
                std::string fkey;
                if (!validate_setting_field(item, fkey, budget_bytes, err)) {
                    return Result<void>::fail(ErrorCode::FormatError, err);
                }
                if (!field_keys.insert(fkey).second) {
                    return Result<void>::fail(ErrorCode::FormatError,
                                              "Duplicate setting key: " + fkey);
                }
                ++field_count;
                if (field_count > 32u) {
                    return Result<void>::fail(ErrorCode::FormatError,
                                              "settings exceeds 32 field limit");
                }
            }
        }
        if (budget_bytes > kMaxSettingsBytes) {
            return Result<void>::fail(ErrorCode::FormatError,
                                      "settings serialization upper bound exceeds 48 KiB");
        }
    }

    return Result<void>::ok();
}

RuntimeConfig build_runtime_config(const TyranorSettings& settings,
                                   const PlayerProbeReport& probe) {
    RuntimeConfig cfg{};
    cfg.width = static_cast<uint32_t>(std::clamp(settings.width, 320, 3840));
    cfg.height = static_cast<uint32_t>(std::clamp(settings.height, 240, 2160));
    cfg.forbid_jit = !target_allows_jit() || settings.forbid_jit;
    cfg.enable_debug_trace = settings.debug_trace;
    cfg.game_data_dir = probe.data_dir_path;
    if (!probe.data_dir_path.empty()) {
        cfg.managed_dir = (fs::path(probe.data_dir_path) / "Managed").string();
    }
    cfg.bcl_dir = settings.bcl_dir;
    return cfg;
}

Result<TyranorLaunchPlan> prepare_launch(const TyranorLaunchIntent& intent) {
    if (intent.folder_path.empty()) {
        return Result<TyranorLaunchPlan>::fail(ErrorCode::InvalidArgument,
                                               "Missing required FOLDER_PATH extra");
    }
    if (!fs::path(intent.folder_path).is_absolute()) {
        return Result<TyranorLaunchPlan>::fail(ErrorCode::InvalidArgument,
                                               "FOLDER_PATH must be an absolute path");
    }
    auto probe_r = probe_player_directory(intent.folder_path);
    if (!probe_r) {
        return Result<TyranorLaunchPlan>::fail(probe_r.error().code, probe_r.error().message);
    }

    TyranorLaunchPlan plan{};
    plan.folder_path = intent.folder_path;
    plan.game_title = intent.game_title;
    plan.protocol_version = intent.protocol_version;
    plan.settings = parse_settings_json(intent.settings_json, &plan.warnings);
    if (intent.protocol_version != kProtocolVersion) {
        plan.warnings.push_back("Unexpected PROTOCOL_VERSION=" +
                                std::to_string(intent.protocol_version) + " (expected 1)");
    }
    plan.probe = std::move(probe_r.value());
    plan.runtime_config = build_runtime_config(plan.settings, plan.probe);
    return Result<TyranorLaunchPlan>::ok(std::move(plan));
}

std::string format_launch_summary(const TyranorLaunchPlan& plan) {
    std::ostringstream os;
    os << "Proscenia Tyranor-Next Compatibility Layer (protocol " << plan.protocol_version << ")\n";
    if (!plan.game_title.empty()) {
        os << "Title: " << plan.game_title << "\n";
    }
    os << "Folder: " << plan.folder_path << "\n";
    os << "Probe: " << support_status_label(plan.probe.support) << " - " << plan.probe.summary
       << "\n";
    if (plan.probe.unity_version.is_valid()) {
        os << "Unity Version: " << plan.probe.unity_version.raw << "\n";
    }
    os << "Managed DLLs: " << plan.probe.managed_dll_names.size()
       << ", Asset Files: " << plan.probe.serialized_asset_files.size() << "\n";
    os << "Config: " << plan.runtime_config.width << "x" << plan.runtime_config.height
       << ", forbid_jit=" << (plan.runtime_config.forbid_jit ? "true" : "false")
       << ", skip_splash=" << (plan.settings.skip_splash ? "true" : "false")
       << ", silent=" << (plan.settings.silent ? "true" : "false")
       << ", debug_trace=" << (plan.settings.debug_trace ? "true" : "false") << "\n";
    if (!plan.settings.bcl_dir.empty()) {
        os << "BCL Dir: " << plan.settings.bcl_dir << "\n";
    }
    if (!plan.warnings.empty()) {
        os << "Warnings:\n";
        for (const auto& w : plan.warnings) {
            os << "  - " << w << "\n";
        }
    }
    return os.str();
}

// ---------------------------------------------------------------------------
// TyranorPlaytimeTracker
// ---------------------------------------------------------------------------

Result<void> TyranorPlaytimeTracker::start_session(const std::string& folder_path,
                                                   const std::string& package_name,
                                                   int64_t wall_started_at_millis,
                                                   const std::string& session_id,
                                                   const std::string& record_id) {
    if (folder_path.empty() || !fs::path(folder_path).is_absolute()) {
        return Result<void>::fail(ErrorCode::InvalidArgument,
                                  "Playtime folder_path must be absolute");
    }
    if (!is_valid_package_name(package_name)) {
        return Result<void>::fail(ErrorCode::InvalidArgument,
                                  "Invalid Tyranor module package name: " + package_name);
    }
    if (wall_started_at_millis < kMinWallMillis || wall_started_at_millis > kMaxWallMillis) {
        return Result<void>::fail(ErrorCode::InvalidArgument,
                                  "wall_started_at_millis outside years 0001-9999");
    }

    const std::string resolved_session_id =
        session_id.empty() ? ("session-" + std::to_string(wall_started_at_millis)) : session_id;
    const std::string resolved_record_id =
        record_id.empty() ? (resolved_session_id + "-seg-1") : record_id;
    if (!is_valid_playtime_id(resolved_session_id) || !is_valid_playtime_id(resolved_record_id)) {
        return Result<void>::fail(ErrorCode::InvalidArgument, "Invalid sessionId or recordId");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    folder_path_ = folder_path;
    package_name_ = package_name;
    session_id_ = resolved_session_id;
    wall_started_at_millis_ = wall_started_at_millis;
    records_.clear();
    record_index_.clear();
    next_segment_seq_ = 1;
    has_current_record_ = false;
    current_record_index_ = 0;

    int64_t max_order = kMinWallMillis - 1LL;
    const fs::path formal_path = fs::path(folder_path_) / (package_name_ + ".tynplaytime");
    std::error_code ec;
    if (fs::is_regular_file(formal_path, ec)) {
        const auto sz = fs::file_size(formal_path, ec);
        if (!ec && sz > 0u && sz <= kMaxPlaytimeBytes) {
            std::ifstream ifs(formal_path, std::ios::binary);
            std::string existing(static_cast<size_t>(sz), '\0');
            if (ifs.read(existing.data(), static_cast<std::streamsize>(sz))) {
                JsonValue root;
                std::string parse_err;
                JsonParser parser(existing);
                if (parser.parse(root, parse_err) && root.kind == JsonValue::Kind::Object) {
                    const auto* ver = root.find("version");
                    const auto* recs = root.find("records");
                    if (ver && ver->kind == JsonValue::Kind::Integer && ver->int_val == 1 && recs &&
                        recs->kind == JsonValue::Kind::Array &&
                        recs->arr_val.size() <= kMaxPlaytimeRecords) {
                        std::vector<PlaytimeRecord> loaded;
                        std::unordered_map<std::string, size_t> loaded_idx;
                        bool all_valid = true;
                        size_t day_entries = 0;
                        for (const auto& entry : recs->arr_val) {
                            PlaytimeRecord rec;
                            if (!validate_playtime_record(entry, rec)) {
                                all_valid = false;
                                break;
                            }
                            if (loaded_idx.find(rec.record_id) != loaded_idx.end()) {
                                all_valid = false;
                                break;
                            }
                            day_entries += rec.days.size();
                            if (day_entries > kMaxPlaytimeDayEntries) {
                                all_valid = false;
                                break;
                            }
                            max_order = std::max(max_order, rec.session_order_millis);
                            loaded_idx.emplace(rec.record_id, loaded.size());
                            loaded.push_back(std::move(rec));
                        }
                        if (all_valid) {
                            records_ = std::move(loaded);
                            record_index_ = std::move(loaded_idx);
                        }
                    }
                }
            }
        }
    }

    if (max_order >= kMinWallMillis) {
        const int64_t next_min = (max_order < kMaxWallMillis) ? (max_order + 1LL) : kMaxWallMillis;
        session_order_millis_ = std::max(wall_started_at_millis_, next_min);
    } else {
        session_order_millis_ = wall_started_at_millis_;
    }

    PlaytimeRecord first{};
    first.record_id = resolved_record_id;
    first.session_id = session_id_;
    first.session_order_millis = session_order_millis_;
    first.wall_started_at_millis = wall_started_at_millis_;
    first.ended_at_millis = wall_started_at_millis_;
    if (record_index_.find(first.record_id) != record_index_.end()) {
        return Result<void>::fail(ErrorCode::InvalidArgument,
                                  "recordId already exists in playtime snapshot: " +
                                      first.record_id);
    }
    current_record_index_ = records_.size();
    record_index_.emplace(first.record_id, current_record_index_);
    records_.push_back(std::move(first));
    has_current_record_ = true;
    active_ = true;
    next_segment_seq_ = 2;
    return Result<void>::ok();
}

Result<void> TyranorPlaytimeTracker::begin_new_segment(const std::string& record_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_) {
        return Result<void>::fail(ErrorCode::InvalidArgument, "Playtime session not started");
    }
    const std::string next_id =
        record_id.empty() ? (session_id_ + "-seg-" + std::to_string(next_segment_seq_)) : record_id;
    if (!is_valid_playtime_id(next_id)) {
        return Result<void>::fail(ErrorCode::InvalidArgument, "Invalid recordId: " + next_id);
    }
    if (record_index_.find(next_id) != record_index_.end()) {
        return Result<void>::fail(ErrorCode::InvalidArgument,
                                  "Duplicate recordId in playtime snapshot: " + next_id);
    }
    PlaytimeRecord rec{};
    rec.record_id = next_id;
    rec.session_id = session_id_;
    rec.session_order_millis = session_order_millis_;
    rec.wall_started_at_millis = wall_started_at_millis_;
    rec.ended_at_millis = wall_started_at_millis_;
    current_record_index_ = records_.size();
    record_index_.emplace(rec.record_id, current_record_index_);
    records_.push_back(std::move(rec));
    has_current_record_ = true;
    ++next_segment_seq_;
    return Result<void>::ok();
}

void TyranorPlaytimeTracker::add_active_duration(int64_t delta_millis, int64_t local_epoch_day,
                                                 int64_t wall_ended_at_millis) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_ || !has_current_record_ || delta_millis <= 0) {
        return;
    }
    if (local_epoch_day < kMinEpochDay || local_epoch_day > kMaxEpochDay) {
        return;
    }
    auto& rec = records_[current_record_index_];
    const int64_t remaining = kMaxSegmentDurationMillis - rec.duration_millis;
    const int64_t add = std::min(delta_millis, remaining);
    if (add <= 0) {
        return;
    }
    rec.duration_millis += add;
    rec.ended_at_millis = std::clamp(wall_ended_at_millis, kMinWallMillis, kMaxWallMillis);
    auto it = std::find_if(rec.days.begin(), rec.days.end(),
                           [local_epoch_day](const PlaytimeDayEntry& d) {
                               return d.epoch_day == local_epoch_day;
                           });
    if (it != rec.days.end()) {
        it->millis += add;
    } else {
        rec.days.push_back(PlaytimeDayEntry{local_epoch_day, add});
        std::sort(rec.days.begin(), rec.days.end(),
                  [](const PlaytimeDayEntry& a, const PlaytimeDayEntry& b) {
                      return a.epoch_day < b.epoch_day;
                  });
    }
}

Result<bool> TyranorPlaytimeTracker::publish() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!active_ || !has_current_record_) {
        return Result<bool>::fail(ErrorCode::InvalidArgument, "Playtime session not started");
    }

    // Only include segments that have accumulated positive duration so every day entry stays > 0
    // and empty zero-length launches do not consume record capacity.
    std::vector<PlaytimeRecord> snapshot;
    snapshot.reserve(records_.size());
    size_t total_days = 0;
    for (const auto& rec : records_) {
        if (rec.duration_millis <= 0) continue;
        total_days += rec.days.size();
        snapshot.push_back(rec);
    }
    if (snapshot.empty()) {
        return Result<bool>::ok(false);
    }
    if (snapshot.size() > kMaxPlaytimeRecords) {
        return Result<bool>::fail(ErrorCode::FormatError,
                                  "Playtime snapshot exceeds 16,384 record limit");
    }
    if (total_days > kMaxPlaytimeDayEntries) {
        return Result<bool>::fail(ErrorCode::FormatError,
                                  "Playtime snapshot exceeds 32,768 day entry limit");
    }

    const std::string json = serialize_playtime_json(snapshot);
    if (json.size() > kMaxPlaytimeBytes) {
        return Result<bool>::fail(ErrorCode::FormatError,
                                  "Playtime snapshot exceeds 4 MiB limit");
    }

    const fs::path final_path = fs::path(folder_path_) / (package_name_ + ".tynplaytime");
    const fs::path tmp_path = fs::path(folder_path_) / (package_name_ + ".tynplaytime.tmp");
    if (auto w = write_file_atomic(tmp_path.string(), final_path.string(), json); !w) {
        return Result<bool>::fail(w.error().code, w.error().message);
    }
    return Result<bool>::ok(true);
}

std::string TyranorPlaytimeTracker::playtime_file_path() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (folder_path_.empty() || package_name_.empty()) return {};
    return (fs::path(folder_path_) / (package_name_ + ".tynplaytime")).string();
}

std::string TyranorPlaytimeTracker::temp_file_path() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (folder_path_.empty() || package_name_.empty()) return {};
    return (fs::path(folder_path_) / (package_name_ + ".tynplaytime.tmp")).string();
}

int64_t TyranorPlaytimeTracker::current_session_order_millis() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_order_millis_;
}

int64_t TyranorPlaytimeTracker::current_segment_duration_millis() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!has_current_record_) return 0;
    return records_[current_record_index_].duration_millis;
}

size_t TyranorPlaytimeTracker::record_count() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return records_.size();
}

} // namespace proscenia::tyranor
