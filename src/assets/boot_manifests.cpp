#include "proscenia/assets/boot_manifests.hpp"

#include "proscenia/assets/binary_reader.hpp"

#include <cctype>
#include <cstdlib>
#include <map>

namespace proscenia {

namespace {

// Minimal strict-enough JSON parser for Unity's generated flat boot manifests.
class MiniJson {
public:
    explicit MiniJson(std::string_view src) noexcept : src_(src) {}

    void skip_ws() noexcept {
        while (pos_ < src_.size() &&
               std::isspace(static_cast<unsigned char>(src_[pos_]))) {
            ++pos_;
        }
    }

    bool consume(char c) noexcept {
        skip_ws();
        if (pos_ < src_.size() && src_[pos_] == c) {
            ++pos_;
            return true;
        }
        return false;
    }

    Result<std::string> parse_string() {
        skip_ws();
        if (pos_ >= src_.size() || src_[pos_] != '"') {
            return Result<std::string>::fail(ErrorCode::FormatError, "Expected JSON string");
        }
        ++pos_;
        std::string out;
        while (pos_ < src_.size()) {
            const char ch = src_[pos_++];
            if (ch == '"') {
                return Result<std::string>::ok(std::move(out));
            }
            if (ch == '\\') {
                if (pos_ >= src_.size()) {
                    return Result<std::string>::fail(ErrorCode::FormatError,
                                                     "Truncated JSON escape");
                }
                const char esc = src_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (pos_ + 4u > src_.size()) {
                            return Result<std::string>::fail(ErrorCode::FormatError,
                                                             "Truncated \\u escape");
                        }
                        pos_ += 4u;
                        out.push_back('?');
                        break;
                    }
                    default: out.push_back(esc); break;
                }
            } else {
                out.push_back(ch);
            }
        }
        return Result<std::string>::fail(ErrorCode::FormatError, "Unterminated JSON string");
    }

    Result<int32_t> parse_i32() {
        skip_ws();
        const size_t start = pos_;
        if (pos_ < src_.size() && src_[pos_] == '-') ++pos_;
        while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) {
            ++pos_;
        }
        if (pos_ == start || (pos_ == start + 1 && src_[start] == '-')) {
            return Result<int32_t>::fail(ErrorCode::FormatError, "Expected JSON integer");
        }
        std::string num(src_.substr(start, pos_ - start));
        return Result<int32_t>::ok(static_cast<int32_t>(std::strtol(num.c_str(), nullptr, 10)));
    }

    Result<bool> parse_bool() {
        skip_ws();
        if (src_.substr(pos_, 4) == "true") {
            pos_ += 4;
            return Result<bool>::ok(true);
        }
        if (src_.substr(pos_, 5) == "false") {
            pos_ += 5;
            return Result<bool>::ok(false);
        }
        return Result<bool>::fail(ErrorCode::FormatError, "Expected JSON boolean");
    }

    Result<void> skip_value() {
        skip_ws();
        if (pos_ >= src_.size()) {
            return Result<void>::fail(ErrorCode::FormatError, "Unexpected end of JSON");
        }
        const char ch = src_[pos_];
        if (ch == '"') {
            auto s = parse_string();
            return s ? Result<void>::ok() : Result<void>::fail(s.error().code, s.error().message);
        }
        if (ch == '{') {
            ++pos_;
            if (consume('}')) return Result<void>::ok();
            while (true) {
                auto k = parse_string();
                if (!k) return Result<void>::fail(k.error().code, k.error().message);
                if (!consume(':')) {
                    return Result<void>::fail(ErrorCode::FormatError, "Expected ':' in JSON");
                }
                if (auto v = skip_value(); !v) return v;
                if (consume('}')) return Result<void>::ok();
                if (!consume(',')) {
                    return Result<void>::fail(ErrorCode::FormatError, "Expected ',' or '}'");
                }
            }
        }
        if (ch == '[') {
            ++pos_;
            if (consume(']')) return Result<void>::ok();
            while (true) {
                if (auto v = skip_value(); !v) return v;
                if (consume(']')) return Result<void>::ok();
                if (!consume(',')) {
                    return Result<void>::fail(ErrorCode::FormatError, "Expected ',' or ']'");
                }
            }
        }
        while (pos_ < src_.size() && src_[pos_] != ',' && src_[pos_] != '}' && src_[pos_] != ']' &&
               !std::isspace(static_cast<unsigned char>(src_[pos_]))) {
            ++pos_;
        }
        return Result<void>::ok();
    }

    [[nodiscard]] char peek() noexcept {
        skip_ws();
        return pos_ < src_.size() ? src_[pos_] : '\0';
    }

private:
    std::string_view src_;
    size_t pos_ = 0;
};

} // namespace

const char* runtime_init_load_type_name(int32_t load_type) noexcept {
    switch (load_type) {
        case 0: return "AfterSceneLoad";
        case 1: return "BeforeSceneLoad";
        case 2: return "AfterAssembliesLoaded";
        case 3: return "BeforeSplashScreen";
        case 4: return "SubsystemRegistration";
        default: return "Unknown";
    }
}

Result<std::vector<RuntimeInitEntry>> parse_runtime_initialize_on_loads(
    std::string_view json_text) {
    MiniJson j(json_text);
    if (!j.consume('{')) {
        return Result<std::vector<RuntimeInitEntry>>::fail(
            ErrorCode::FormatError, "Expected root object in RuntimeInitializeOnLoads.json");
    }
    std::vector<RuntimeInitEntry> entries;
    if (j.consume('}')) {
        return Result<std::vector<RuntimeInitEntry>>::ok(std::move(entries));
    }

    while (true) {
        auto key_r = j.parse_string();
        if (!key_r || !j.consume(':')) {
            return Result<std::vector<RuntimeInitEntry>>::fail(
                ErrorCode::FormatError, "Invalid key in RuntimeInitializeOnLoads.json");
        }
        if (key_r.value() == "root") {
            if (!j.consume('[')) {
                return Result<std::vector<RuntimeInitEntry>>::fail(
                    ErrorCode::FormatError, "Expected array for 'root'");
            }
            if (!j.consume(']')) {
                while (true) {
                    if (!j.consume('{')) {
                        return Result<std::vector<RuntimeInitEntry>>::fail(
                            ErrorCode::FormatError, "Expected object in 'root'");
                    }
                    RuntimeInitEntry entry{};
                    if (!j.consume('}')) {
                        while (true) {
                            auto fk_r = j.parse_string();
                            if (!fk_r || !j.consume(':')) {
                                return Result<std::vector<RuntimeInitEntry>>::fail(
                                    ErrorCode::FormatError, "Invalid field in entry");
                            }
                            const auto& fk = fk_r.value();
                            if (fk == "assemblyName") {
                                auto v = j.parse_string();
                                if (!v) return Result<std::vector<RuntimeInitEntry>>::fail(v.error().code, v.error().message);
                                entry.assembly_name = v.value();
                            } else if (fk == "nameSpace") {
                                auto v = j.parse_string();
                                if (!v) return Result<std::vector<RuntimeInitEntry>>::fail(v.error().code, v.error().message);
                                entry.namespace_name = v.value();
                            } else if (fk == "className") {
                                auto v = j.parse_string();
                                if (!v) return Result<std::vector<RuntimeInitEntry>>::fail(v.error().code, v.error().message);
                                entry.class_name = v.value();
                            } else if (fk == "methodName") {
                                auto v = j.parse_string();
                                if (!v) return Result<std::vector<RuntimeInitEntry>>::fail(v.error().code, v.error().message);
                                entry.method_name = v.value();
                            } else if (fk == "loadTypes") {
                                auto v = j.parse_i32();
                                if (!v) return Result<std::vector<RuntimeInitEntry>>::fail(v.error().code, v.error().message);
                                entry.load_type = v.value();
                            } else if (fk == "isUnityClass") {
                                auto v = j.parse_bool();
                                if (!v) return Result<std::vector<RuntimeInitEntry>>::fail(v.error().code, v.error().message);
                                entry.is_unity_class = v.value();
                            } else {
                                if (auto s = j.skip_value(); !s) {
                                    return Result<std::vector<RuntimeInitEntry>>::fail(
                                        s.error().code, s.error().message);
                                }
                            }
                            if (j.consume('}')) break;
                            if (!j.consume(',')) {
                                return Result<std::vector<RuntimeInitEntry>>::fail(
                                    ErrorCode::FormatError, "Expected ',' or '}' in entry");
                            }
                        }
                    }
                    entries.push_back(std::move(entry));
                    if (j.consume(']')) break;
                    if (!j.consume(',')) {
                        return Result<std::vector<RuntimeInitEntry>>::fail(
                            ErrorCode::FormatError, "Expected ',' or ']' in root array");
                    }
                }
            }
        } else {
            if (auto s = j.skip_value(); !s) {
                return Result<std::vector<RuntimeInitEntry>>::fail(s.error().code,
                                                                   s.error().message);
            }
        }
        if (j.consume('}')) break;
        if (!j.consume(',')) {
            return Result<std::vector<RuntimeInitEntry>>::fail(
                ErrorCode::FormatError, "Expected ',' or '}' in root object");
        }
    }

    return Result<std::vector<RuntimeInitEntry>>::ok(std::move(entries));
}

Result<std::vector<RuntimeInitEntry>> load_runtime_initialize_on_loads(
    const std::string& path_utf8) {
    auto bytes_r = read_file_bytes(path_utf8, 16u * 1024u * 1024u);
    if (!bytes_r) {
        return Result<std::vector<RuntimeInitEntry>>::fail(bytes_r.error().code,
                                                           bytes_r.error().message);
    }
    const auto& b = bytes_r.value();
    return parse_runtime_initialize_on_loads(
        std::string_view(reinterpret_cast<const char*>(b.data()), b.size()));
}

Result<ScriptingAssembliesManifest> parse_scripting_assemblies(std::string_view json_text) {
    MiniJson j(json_text);
    if (!j.consume('{')) {
        return Result<ScriptingAssembliesManifest>::fail(
            ErrorCode::FormatError, "Expected root object in ScriptingAssemblies.json");
    }
    ScriptingAssembliesManifest out{};
    if (j.consume('}')) {
        return Result<ScriptingAssembliesManifest>::ok(std::move(out));
    }

    while (true) {
        auto key_r = j.parse_string();
        if (!key_r || !j.consume(':')) {
            return Result<ScriptingAssembliesManifest>::fail(
                ErrorCode::FormatError, "Invalid key in ScriptingAssemblies.json");
        }
        if (key_r.value() == "names") {
            if (!j.consume('[')) {
                return Result<ScriptingAssembliesManifest>::fail(ErrorCode::FormatError,
                                                                 "Expected array for 'names'");
            }
            if (!j.consume(']')) {
                while (true) {
                    auto v = j.parse_string();
                    if (!v) return Result<ScriptingAssembliesManifest>::fail(v.error().code, v.error().message);
                    out.names.push_back(v.value());
                    if (j.consume(']')) break;
                    if (!j.consume(',')) {
                        return Result<ScriptingAssembliesManifest>::fail(
                            ErrorCode::FormatError, "Expected ',' or ']' in names");
                    }
                }
            }
        } else if (key_r.value() == "types") {
            if (!j.consume('[')) {
                return Result<ScriptingAssembliesManifest>::fail(ErrorCode::FormatError,
                                                                 "Expected array for 'types'");
            }
            if (!j.consume(']')) {
                while (true) {
                    auto v = j.parse_i32();
                    if (!v) return Result<ScriptingAssembliesManifest>::fail(v.error().code, v.error().message);
                    out.types.push_back(v.value());
                    if (j.consume(']')) break;
                    if (!j.consume(',')) {
                        return Result<ScriptingAssembliesManifest>::fail(
                            ErrorCode::FormatError, "Expected ',' or ']' in types");
                    }
                }
            }
        } else {
            if (auto s = j.skip_value(); !s) {
                return Result<ScriptingAssembliesManifest>::fail(s.error().code, s.error().message);
            }
        }
        if (j.consume('}')) break;
        if (!j.consume(',')) {
            return Result<ScriptingAssembliesManifest>::fail(
                ErrorCode::FormatError, "Expected ',' or '}' in ScriptingAssemblies.json");
        }
    }
    return Result<ScriptingAssembliesManifest>::ok(std::move(out));
}

Result<ScriptingAssembliesManifest> load_scripting_assemblies(const std::string& path_utf8) {
    auto bytes_r = read_file_bytes(path_utf8, 16u * 1024u * 1024u);
    if (!bytes_r) {
        return Result<ScriptingAssembliesManifest>::fail(bytes_r.error().code,
                                                         bytes_r.error().message);
    }
    const auto& b = bytes_r.value();
    return parse_scripting_assemblies(
        std::string_view(reinterpret_cast<const char*>(b.data()), b.size()));
}

} // namespace proscenia
