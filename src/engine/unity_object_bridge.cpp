#include "unitas/engine/unity_object_bridge.hpp"

#include "unitas/assets/binary_reader.hpp"
#include "unitas/assets/object_decoders.hpp"
#include "unitas/core/log.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace unitas {

namespace {

// Public Unity 6000.x blittable interop struct layouts:
//  ManagedSpanWrapper:    { void* begin; int32_t length; }
//  BlittableArrayWrapper: { void* data;  int32_t size; int32_t updateFlags; }
struct ManagedSpanWrapper {
    const void* begin = nullptr;
    int32_t length = 0;
};

struct BlittableArrayWrapper {
    void* data = nullptr;
    int32_t size = 0;
    int32_t update_flags = 0;
};

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::u16string utf8_to_utf16_basic(std::string_view s) {
    std::u16string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const uint8_t b0 = static_cast<uint8_t>(s[i]);
        if (b0 < 0x80u) {
            out.push_back(static_cast<char16_t>(b0));
            ++i;
        } else if ((b0 & 0xE0u) == 0xC0u && i + 1u < s.size()) {
            const uint32_t cp = ((b0 & 0x1Fu) << 6u) | (static_cast<uint8_t>(s[i + 1u]) & 0x3Fu);
            out.push_back(static_cast<char16_t>(cp));
            i += 2u;
        } else if ((b0 & 0xF0u) == 0xE0u && i + 2u < s.size()) {
            const uint32_t cp = ((b0 & 0x0Fu) << 12u) |
                                ((static_cast<uint8_t>(s[i + 1u]) & 0x3Fu) << 6u) |
                                (static_cast<uint8_t>(s[i + 2u]) & 0x3Fu);
            out.push_back(static_cast<char16_t>(cp));
            i += 3u;
        } else if ((b0 & 0xF8u) == 0xF0u && i + 3u < s.size()) {
            uint32_t cp = ((b0 & 0x07u) << 18u) |
                          ((static_cast<uint8_t>(s[i + 1u]) & 0x3Fu) << 12u) |
                          ((static_cast<uint8_t>(s[i + 2u]) & 0x3Fu) << 6u) |
                          (static_cast<uint8_t>(s[i + 3u]) & 0x3Fu);
            cp -= 0x10000u;
            out.push_back(static_cast<char16_t>(0xD800u + (cp >> 10u)));
            out.push_back(static_cast<char16_t>(0xDC00u + (cp & 0x3FFu)));
            i += 4u;
        } else {
            out.push_back(u'?');
            ++i;
        }
    }
    return out;
}

// Minimal recursive-descent JSON field populator for UnityEngine.JsonUtility::FromJsonInternal.
// Currently populates string and string[] fields directly through the pure C11 script ABI.
class SimpleJsonPopulator {
public:
    SimpleJsonPopulator(std::string_view src, unitas_script_host_t* host, unitas_vm_object_t target)
        : src_(src), host_(host), target_(target) {
        // Skip optional UTF-8 BOM.
        if (src_.size() >= 3u && static_cast<uint8_t>(src_[0]) == 0xEFu &&
            static_cast<uint8_t>(src_[1]) == 0xBBu && static_cast<uint8_t>(src_[2]) == 0xBFu) {
            pos_ = 3u;
        }
    }

    bool populate_object(unitas_error_buf_t* out_err) {
        skip_ws();
        if (!consume('{')) return false;
        skip_ws();
        if (peek() == '}') {
            ++pos_;
            return true;
        }
        while (pos_ < src_.size()) {
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (!consume(':')) return false;
            skip_ws();
            const char c = peek();
            if (c == '[') {
                std::vector<std::string> items;
                if (!parse_string_array(items)) return false;
                if (host_->vtable->create_string_array && host_->vtable->set_field_object) {
                    std::vector<unitas_utf8_view_t> views;
                    views.reserve(items.size());
                    for (const auto& s : items) {
                        views.push_back({s.data(), s.size()});
                    }
                    unitas_vm_object_t arr = UNITAS_VM_HANDLE_NULL;
                    if (host_->vtable->create_string_array(host_, views.data(), views.size(), &arr,
                                                           out_err) == UNITAS_SCRIPT_OK) {
                        (void)host_->vtable->set_field_object(host_, target_, key.c_str(), arr);
                    }
                }
            } else {
                if (!skip_value()) return false;
            }
            skip_ws();
            if (consume(',')) {
                skip_ws();
                continue;
            }
            return consume('}');
        }
        return false;
    }

private:
    void skip_ws() noexcept {
        while (pos_ < src_.size()) {
            const unsigned char c = static_cast<unsigned char>(src_[pos_]);
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
            else break;
        }
    }

    char peek() const noexcept { return pos_ < src_.size() ? src_[pos_] : '\0'; }

    bool consume(char ch) noexcept {
        if (peek() == ch) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool parse_string(std::string& out) {
        skip_ws();
        if (!consume('"')) return false;
        out.clear();
        while (pos_ < src_.size()) {
            const char c = src_[pos_++];
            if (c == '"') return true;
            if (c == '\\' && pos_ < src_.size()) {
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
                    case 'u':
                        if (pos_ + 4u <= src_.size()) {
                            unsigned int cp = 0;
                            for (int i = 0; i < 4; ++i) {
                                const char h = src_[pos_++];
                                cp <<= 4u;
                                if (h >= '0' && h <= '9') cp |= static_cast<unsigned int>(h - '0');
                                else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned int>(h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned int>(h - 'A' + 10);
                            }
                            if (cp < 0x80u) {
                                out.push_back(static_cast<char>(cp));
                            } else if (cp < 0x800u) {
                                out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
                                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                            } else {
                                out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
                                out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
                                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                            }
                        }
                        break;
                    default: out.push_back(esc); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parse_string_array(std::vector<std::string>& out) {
        if (!consume('[')) return false;
        skip_ws();
        if (consume(']')) return true;
        while (pos_ < src_.size()) {
            skip_ws();
            if (peek() != '"') {
                if (!skip_value()) return false;
            } else {
                std::string s;
                if (!parse_string(s)) return false;
                out.push_back(std::move(s));
            }
            skip_ws();
            if (consume(',')) continue;
            return consume(']');
        }
        return false;
    }

    bool skip_value() {
        skip_ws();
        const char c = peek();
        if (c == '"') {
            std::string dummy;
            return parse_string(dummy);
        }
        if (c == '{') {
            ++pos_;
            skip_ws();
            if (consume('}')) return true;
            while (pos_ < src_.size()) {
                std::string k;
                if (!parse_string(k)) return false;
                skip_ws();
                if (!consume(':')) return false;
                if (!skip_value()) return false;
                skip_ws();
                if (consume(',')) continue;
                return consume('}');
            }
            return false;
        }
        if (c == '[') {
            ++pos_;
            skip_ws();
            if (consume(']')) return true;
            while (pos_ < src_.size()) {
                if (!skip_value()) return false;
                skip_ws();
                if (consume(',')) continue;
                return consume(']');
            }
            return false;
        }
        while (pos_ < src_.size()) {
            const char ch = src_[pos_];
            if (ch == ',' || ch == '}' || ch == ']' || ch == ' ' || ch == '\t' || ch == '\r' ||
                ch == '\n') {
                return true;
            }
            ++pos_;
        }
        return true;
    }

    std::string_view src_;
    unitas_script_host_t* host_ = nullptr;
    unitas_vm_object_t target_ = UNITAS_VM_HANDLE_NULL;
    size_t pos_ = 0;
};

} // namespace

UnityObjectBridge::~UnityObjectBridge() {
    objects_.clear();
    by_ptr_.clear();
    by_resource_key_.clear();
    by_asset_key_.clear();
    assemblies_.clear();
    classes_.clear();
}

const NativeAssetObject* UnityObjectBridge::find_native(const void* cached_ptr) const noexcept {
    if (!cached_ptr) return nullptr;
    auto it = by_ptr_.find(cached_ptr);
    return it != by_ptr_.end() ? it->second : nullptr;
}

NativeAssetObject* UnityObjectBridge::find_native_mut(const void* cached_ptr) noexcept {
    if (!cached_ptr) return nullptr;
    auto it = by_ptr_.find(cached_ptr);
    return it != by_ptr_.end() ? it->second : nullptr;
}

void UnityObjectBridge::release_all(unitas_script_host_t* host) {
    if (host && host->vtable && host->vtable->release_handle) {
        for (auto& obj : objects_) {
            if (obj->gc_handle != UNITAS_VM_HANDLE_NULL) {
                host->vtable->release_handle(host, obj->gc_handle);
                obj->gc_handle = UNITAS_VM_HANDLE_NULL;
            }
        }
    }
    by_resource_key_.clear();
    by_asset_key_.clear();
    by_ptr_.clear();
    assemblies_.clear();
    classes_.clear();
    objects_.clear();
}

NativeAssetObject* UnityObjectBridge::attach_native(unitas_script_host_t* host,
                                                    unitas_vm_object_t vm_obj, int32_t class_id,
                                                    std::string name) {
    auto nat = std::make_unique<NativeAssetObject>();
    nat->instance_id = next_instance_id_++;
    nat->class_id = class_id;
    nat->name_utf8 = std::move(name);
    nat->name_utf16 = utf8_to_utf16_basic(nat->name_utf8);
    if (host && host->vtable && host->vtable->set_field_ptr && vm_obj != UNITAS_VM_HANDLE_NULL) {
        (void)host->vtable->set_field_ptr(host, vm_obj, "m_CachedPtr", nat.get());
    }
    if (host && host->vtable && host->vtable->retain_handle && vm_obj != UNITAS_VM_HANDLE_NULL) {
        (void)host->vtable->retain_handle(host, vm_obj, 0, &nat->gc_handle);
    }
    NativeAssetObject* raw_ptr = nat.get();
    by_ptr_.emplace(raw_ptr, raw_ptr);
    objects_.push_back(std::move(nat));
    return raw_ptr;
}

unitas_vm_assembly_t UnityObjectBridge::resolve_assembly(unitas_script_host_t* host,
                                                         const std::string& name) {
    if (!host || !host->vtable || !host->vtable->load_assembly_bytes || name.empty()) {
        return UNITAS_VM_HANDLE_NULL;
    }
    if (auto it = assemblies_.find(name); it != assemblies_.end()) {
        return it->second;
    }
    unitas_vm_assembly_t asm_h = UNITAS_VM_HANDLE_NULL;
    char err_buf[256] = {};
    unitas_error_buf_t err{err_buf, sizeof(err_buf)};
    if (host->vtable->load_assembly_bytes(host, name.c_str(), nullptr, 0, &asm_h, &err) !=
        UNITAS_SCRIPT_OK) {
        asm_h = UNITAS_VM_HANDLE_NULL;
    }
    assemblies_.emplace(name, asm_h);
    return asm_h;
}

unitas_vm_class_t UnityObjectBridge::resolve_class(unitas_script_host_t* host,
                                                   const std::string& asm_name,
                                                   const std::string& ns,
                                                   const std::string& cls_name) {
    if (!host || !host->vtable || !host->vtable->find_class || cls_name.empty()) {
        return UNITAS_VM_HANDLE_NULL;
    }
    const std::string key = asm_name + "::" + ns + "." + cls_name;
    if (auto it = classes_.find(key); it != classes_.end()) {
        return it->second;
    }
    const auto asm_h = resolve_assembly(host, asm_name);
    unitas_vm_class_t cls = UNITAS_VM_HANDLE_NULL;
    if (asm_h != UNITAS_VM_HANDLE_NULL) {
        if (host->vtable->find_class(host, asm_h, ns.c_str(), cls_name.c_str(), &cls) !=
            UNITAS_SCRIPT_OK) {
            cls = UNITAS_VM_HANDLE_NULL;
        }
    }
    classes_.emplace(key, cls);
    return cls;
}

static bool read_scalar_raw(BinaryReader& r, unitas_field_kind_t kind, uint32_t scalar_size,
                     uint64_t& out_raw, bool align_after) {
    out_raw = 0;
    const uint32_t sz = (scalar_size == 1 || scalar_size == 2 || scalar_size == 4 ||
                         scalar_size == 8)
                            ? scalar_size
                            : 4u;
    if (kind == UNITAS_FIELD_BOOL || sz == 1u) {
        auto b = r.read_u8();
        if (!b) return false;
        out_raw = (kind == UNITAS_FIELD_BOOL) ? (b.value() ? 1u : 0u) : b.value();
    } else if (sz == 2u) {
        auto bytes = r.read_bytes(2u);
        if (!bytes) return false;
        const auto s = bytes.value();
        out_raw = (r.byte_order() == ByteOrder::Little)
                      ? static_cast<uint16_t>(s[0] | (s[1] << 8u))
                      : static_cast<uint16_t>((s[0] << 8u) | s[1]);
    } else if (sz == 4u) {
        auto v = r.read_u32();
        if (!v) return false;
        out_raw = v.value();
    } else {
        auto v = r.read_u64();
        if (!v) return false;
        out_raw = v.value();
    }
    if (align_after && sz < 4u) {
        if (!r.align(4u)) return false;
    }
    return true;
}

static bool read_pptr_raw(BinaryReader& r, PPtr& out_pptr) {
    auto fid = r.read_i32();
    auto pid = r.read_i64();
    if (!fid || !pid) return false;
    out_pptr.file_id = fid.value();
    out_pptr.path_id = pid.value();
    return true;
}

void UnityObjectBridge::deserialize_managed_fields(unitas_script_host_t* host,
                                                   unitas_vm_object_t target_obj,
                                                   const ResolvedAssetRef& ref,
                                                   size_t custom_data_offset,
                                                   const std::string& type_label,
                                                   unitas_error_buf_t* out_err) {
    if (!host || !host->vtable || !host->vtable->get_object_class ||
        !host->vtable->get_serializable_fields || !host->vtable->set_field_data ||
        !host->vtable->set_field_list_or_array || !ref.file ||
        custom_data_offset >= ref.payload.size()) {
        return;
    }
    unitas_vm_class_t root_cls = UNITAS_VM_HANDLE_NULL;
    if (host->vtable->get_object_class(host, target_obj, &root_cls) != UNITAS_SCRIPT_OK ||
        root_cls == UNITAS_VM_HANDLE_NULL) {
        return;
    }

    const bool be = ref.file->file.header.big_endian;
    BinaryReader r(ref.payload.subspan(custom_data_offset),
                   be ? ByteOrder::Big : ByteOrder::Little);
    const size_t total_bytes = r.remaining();
    size_t fields_set = 0;
    std::string stop_reason;

    auto resolve_pptr_obj = [&](const PPtr& pp) -> unitas_vm_object_t {
        if (pp.path_id == 0) return UNITAS_VM_HANDLE_NULL;
        auto target_ref = assets_->resolve_pptr(*ref.file, pp);
        if (!target_ref) return UNITAS_VM_HANDLE_NULL;
        auto mat = materialize_object(host, target_ref.value(), out_err, 1);
        if (!mat || !mat.value() || mat.value()->gc_handle == UNITAS_VM_HANDLE_NULL ||
            !host->vtable->resolve_handle) {
            return UNITAS_VM_HANDLE_NULL;
        }
        unitas_vm_object_t resolved = UNITAS_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, mat.value()->gc_handle, &resolved) !=
            UNITAS_SCRIPT_OK) {
            return UNITAS_VM_HANDLE_NULL;
        }
        return resolved;
    };

    auto invoke_ctor_if_present = [&](unitas_vm_class_t cls, unitas_vm_object_t obj) {
        if (!host->vtable->find_method || !host->vtable->invoke_method) return;
        unitas_vm_method_t ctor = UNITAS_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, cls, ".ctor", 0u, &ctor) == UNITAS_SCRIPT_OK &&
            ctor != UNITAS_VM_HANDLE_NULL) {
            char cbuf[256] = {};
            unitas_error_buf_t cerr{cbuf, sizeof(cbuf)};
            (void)host->vtable->invoke_method(host, ctor, obj, 0u, nullptr, nullptr, &cerr);
        }
    };

    std::function<bool(unitas_vm_class_t, unitas_vm_object_t, int)> read_object_fields;
    read_object_fields = [&](unitas_vm_class_t cls, unitas_vm_object_t obj, int depth) -> bool {
        if (depth > 10) {
            stop_reason = "depth_limit";
            return false;
        }
        size_t need = 0;
        if (host->vtable->get_serializable_fields(host, cls, nullptr, 0, &need) !=
            UNITAS_SCRIPT_OK) {
            stop_reason = "enum_fields_failed";
            return false;
        }
        std::vector<unitas_field_desc_t> fields(need);
        if (need > 0 && host->vtable->get_serializable_fields(host, cls, fields.data(), need,
                                                              &need) != UNITAS_SCRIPT_OK) {
            stop_reason = "enum_fields_failed";
            return false;
        }

        for (const auto& f : fields) {
            if (f.kind == UNITAS_FIELD_UNSUPPORTED) {
                stop_reason = std::string("unsupported_field:") + (f.name ? f.name : "?");
                return false;
            }
            if (f.kind == UNITAS_FIELD_STRING) {
                auto s_r = r.read_aligned_string();
                if (!s_r) {
                    stop_reason = std::string("eof_string:") + (f.name ? f.name : "?");
                    return false;
                }
                unitas_utf8_view_t uv{s_r.value().data(), s_r.value().size()};
                if (host->vtable->set_field_data(host, obj, f.field_id, f.kind, &uv, sizeof(uv)) ==
                    UNITAS_SCRIPT_OK) {
                    ++fields_set;
                }
            } else if (f.kind == UNITAS_FIELD_UNITY_OBJECT) {
                PPtr pp{};
                if (!read_pptr_raw(r, pp)) {
                    stop_reason = std::string("eof_pptr:") + (f.name ? f.name : "?");
                    return false;
                }
                const unitas_vm_object_t ptr_obj = resolve_pptr_obj(pp);
                if (host->vtable->set_field_data(host, obj, f.field_id, f.kind, &ptr_obj,
                                                 sizeof(ptr_obj)) == UNITAS_SCRIPT_OK) {
                    ++fields_set;
                }
            } else if (f.kind == UNITAS_FIELD_SERIALIZABLE_VALUE ||
                       f.kind == UNITAS_FIELD_SERIALIZABLE_CLASS) {
                unitas_vm_object_t nested = UNITAS_VM_HANDLE_NULL;
                if (host->vtable->create_object(host, f.value_class, &nested, out_err) !=
                        UNITAS_SCRIPT_OK ||
                    nested == UNITAS_VM_HANDLE_NULL) {
                    stop_reason = std::string("alloc_nested:") + (f.name ? f.name : "?");
                    return false;
                }
                if (f.kind == UNITAS_FIELD_SERIALIZABLE_CLASS) {
                    invoke_ctor_if_present(f.value_class, nested);
                }
                if (!read_object_fields(f.value_class, nested, depth + 1)) {
                    return false;
                }
                if (host->vtable->set_field_data(host, obj, f.field_id, f.kind, &nested,
                                                 sizeof(nested)) == UNITAS_SCRIPT_OK) {
                    ++fields_set;
                }
            } else if (f.kind == UNITAS_FIELD_ARRAY || f.kind == UNITAS_FIELD_LIST) {
                if (f.elem_kind == UNITAS_FIELD_UNSUPPORTED) {
                    stop_reason = std::string("unsupported_elem:") + (f.name ? f.name : "?");
                    return false;
                }
                auto cnt_r = r.read_u32();
                if (!cnt_r || cnt_r.value() > 100000u) {
                    stop_reason = std::string("bad_count:") + (f.name ? f.name : "?");
                    return false;
                }
                const uint32_t count = cnt_r.value();
                std::vector<std::string> str_keep;
                std::vector<unitas_value_t> vals(count);
                if (f.elem_kind == UNITAS_FIELD_STRING) {
                    str_keep.reserve(count);
                }
                for (uint32_t i = 0; i < count; ++i) {
                    if (f.elem_kind == UNITAS_FIELD_STRING) {
                        auto s_r = r.read_aligned_string();
                        if (!s_r) {
                            stop_reason = std::string("eof_arr_str:") + (f.name ? f.name : "?");
                            return false;
                        }
                        str_keep.push_back(std::move(s_r.value()));
                        vals[i].kind = UNITAS_VAL_UTF8_VIEW;
                        vals[i].as.utf8 = {str_keep.back().data(), str_keep.back().size()};
                    } else if (f.elem_kind == UNITAS_FIELD_UNITY_OBJECT) {
                        PPtr pp{};
                        if (!read_pptr_raw(r, pp)) {
                            stop_reason = std::string("eof_arr_pptr:") + (f.name ? f.name : "?");
                            return false;
                        }
                        vals[i].kind = UNITAS_VAL_OBJECT;
                        vals[i].as.obj = resolve_pptr_obj(pp);
                    } else if (f.elem_kind == UNITAS_FIELD_SERIALIZABLE_VALUE ||
                               f.elem_kind == UNITAS_FIELD_SERIALIZABLE_CLASS) {
                        unitas_vm_object_t elem_obj = UNITAS_VM_HANDLE_NULL;
                        if (host->vtable->create_object(host, f.value_class, &elem_obj, out_err) !=
                                UNITAS_SCRIPT_OK ||
                            elem_obj == UNITAS_VM_HANDLE_NULL) {
                            stop_reason = std::string("alloc_arr_elem:") + (f.name ? f.name : "?");
                            return false;
                        }
                        if (f.elem_kind == UNITAS_FIELD_SERIALIZABLE_CLASS) {
                            invoke_ctor_if_present(f.value_class, elem_obj);
                        }
                        if (!read_object_fields(f.value_class, elem_obj, depth + 1)) {
                            return false;
                        }
                        vals[i].kind = UNITAS_VAL_OBJECT;
                        vals[i].as.obj = elem_obj;
                    } else {
                        uint64_t raw = 0;
                        if (!read_scalar_raw(r, f.elem_kind, f.scalar_size, raw, false)) {
                            stop_reason = std::string("eof_arr_scalar:") + (f.name ? f.name : "?");
                            return false;
                        }
                        vals[i].kind = UNITAS_VAL_U64;
                        vals[i].as.u64 = raw;
                    }
                }
                if (!r.align(4u)) {
                    stop_reason = std::string("align_arr:") + (f.name ? f.name : "?");
                    return false;
                }
                if (host->vtable->set_field_list_or_array(host, obj, f.field_id, f.kind,
                                                          f.value_class, f.elem_kind, vals.data(),
                                                          vals.size()) == UNITAS_SCRIPT_OK) {
                    ++fields_set;
                }
            } else {
                uint64_t raw = 0;
                if (!read_scalar_raw(r, f.kind, f.scalar_size, raw, true)) {
                    stop_reason = std::string("eof_scalar:") + (f.name ? f.name : "?");
                    return false;
                }
                const size_t sz = (f.scalar_size == 1 || f.scalar_size == 2 || f.scalar_size == 4 ||
                                   f.scalar_size == 8)
                                      ? f.scalar_size
                                      : 4u;
                if (host->vtable->set_field_data(host, obj, f.field_id, f.kind, &raw, sz) ==
                    UNITAS_SCRIPT_OK) {
                    ++fields_set;
                }
            }
        }
        return true;
    };

    const bool ok = read_object_fields(root_cls, target_obj, 0);
    const size_t consumed = total_bytes - r.remaining();
    if (!ok || r.remaining() != 0) {
        log_message(LogLevel::Warning,
                    "Deserialize partial " + type_label + " fields=" +
                        std::to_string(fields_set) + " bytes=" + std::to_string(consumed) + "/" +
                        std::to_string(total_bytes) +
                        (stop_reason.empty() ? "" : (" stop=" + stop_reason)));
    } else {
        log_message(LogLevel::Info,
                    "Deserialize ok " + type_label + " fields=" + std::to_string(fields_set) +
                        " (" + std::to_string(consumed) + " bytes)");
    }
}

Result<NativeAssetObject*> UnityObjectBridge::materialize_object(unitas_script_host_t* host,
                                                                   const ResolvedAssetRef& ref,
                                                                   unitas_error_buf_t* out_err,
                                                                   int depth) {
    if (!ref.file || !ref.object || !assets_ || !host || !host->vtable) {
        return Result<NativeAssetObject*>::fail(ErrorCode::InvalidArgument,
                                                "Invalid asset ref for materialize_object");
    }
    if (depth > 32) {
        return Result<NativeAssetObject*>::fail(ErrorCode::FormatError,
                                                "Asset hierarchy nesting limit exceeded");
    }
    const std::string asset_key = ref.file->key + "#" + std::to_string(ref.object->path_id);
    if (auto it = by_asset_key_.find(asset_key); it != by_asset_key_.end()) {
        return Result<NativeAssetObject*>::ok(it->second);
    }

    const bool be = ref.file->file.header.big_endian;
    const int32_t cid = ref.object->class_id;

    auto register_asset = [&](NativeAssetObject* nat) {
        nat->file_key = ref.file->key;
        nat->path_id = ref.object->path_id;
        by_asset_key_.emplace(asset_key, nat);
        return Result<NativeAssetObject*>::ok(nat);
    };

    if (cid == 49 && cls_text_asset_ != UNITAS_VM_HANDLE_NULL) {
        auto ta_r = decode_text_asset(ref.payload, be);
        if (!ta_r) {
            return Result<NativeAssetObject*>::fail(ta_r.error().code, ta_r.error().message);
        }
        unitas_vm_object_t vm_obj = UNITAS_VM_HANDLE_NULL;
        if (host->vtable->create_object(host, cls_text_asset_, &vm_obj, out_err) !=
            UNITAS_SCRIPT_OK) {
            return Result<NativeAssetObject*>::fail(ErrorCode::ScriptError,
                                                    "Failed to allocate TextAsset");
        }
        NativeAssetObject* nat = attach_native(host, vm_obj, cid, ta_r.value().name);
        nat->text_bytes = std::move(ta_r.value().script);
        return register_asset(nat);
    }

    if (cid == 1 && cls_game_object_ != UNITAS_VM_HANDLE_NULL) {
        auto go_r = decode_game_object(ref.payload, be);
        if (!go_r) {
            return Result<NativeAssetObject*>::fail(go_r.error().code, go_r.error().message);
        }
        unitas_vm_object_t vm_obj = UNITAS_VM_HANDLE_NULL;
        if (host->vtable->create_object(host, cls_game_object_, &vm_obj, out_err) !=
            UNITAS_SCRIPT_OK) {
            return Result<NativeAssetObject*>::fail(ErrorCode::ScriptError,
                                                    "Failed to allocate GameObject");
        }
        NativeAssetObject* nat = attach_native(host, vm_obj, cid, go_r.value().name);
        nat->active_self = go_r.value().is_active;
        nat->layer = go_r.value().layer;
        nat->tag = go_r.value().tag;
        // Register before recursing into components so back-pointers (Component.gameObject) hit cache.
        (void)register_asset(nat);

        for (const auto& comp_pptr : go_r.value().components) {
            if (comp_pptr.path_id == 0) continue;
            auto comp_ref_r = assets_->resolve_pptr(*ref.file, comp_pptr);
            if (!comp_ref_r) continue;
            auto comp_nat_r = materialize_object(host, comp_ref_r.value(), out_err, depth + 1);
            if (!comp_nat_r || !comp_nat_r.value()) continue;
            NativeAssetObject* comp_nat = comp_nat_r.value();
            if (!comp_nat->owner_go) comp_nat->owner_go = nat;
            if (!nat->transform && (comp_nat->class_id == 4 || comp_nat->class_id == 224)) {
                nat->transform = comp_nat;
            }
            nat->components.push_back(comp_nat);
        }
        return Result<NativeAssetObject*>::ok(nat);
    }

    if ((cid == 4 || cid == 224) && cls_transform_ != UNITAS_VM_HANDLE_NULL) {
        TransformAsset tr{};
        if (cid == 4) {
            auto tr_r = decode_transform(ref.payload, be);
            if (!tr_r) {
                return Result<NativeAssetObject*>::fail(tr_r.error().code, tr_r.error().message);
            }
            tr = std::move(tr_r.value());
        } else {
            auto rtr_r = decode_rect_transform(ref.payload, be);
            if (!rtr_r) {
                return Result<NativeAssetObject*>::fail(rtr_r.error().code, rtr_r.error().message);
            }
            tr = std::move(rtr_r.value().transform);
        }
        const unitas_vm_class_t cls =
            (cid == 224 && cls_rect_transform_ != UNITAS_VM_HANDLE_NULL) ? cls_rect_transform_
                                                                         : cls_transform_;
        unitas_vm_object_t vm_obj = UNITAS_VM_HANDLE_NULL;
        if (host->vtable->create_object(host, cls, &vm_obj, out_err) != UNITAS_SCRIPT_OK) {
            return Result<NativeAssetObject*>::fail(ErrorCode::ScriptError,
                                                    "Failed to allocate Transform");
        }
        NativeAssetObject* nat = attach_native(host, vm_obj, cid, {});
        nat->local_position = tr.local_position;
        nat->local_rotation = tr.local_rotation;
        nat->local_scale = tr.local_scale;
        (void)register_asset(nat);

        if (tr.game_object.path_id != 0) {
            if (auto go_ref = assets_->resolve_pptr(*ref.file, tr.game_object); go_ref) {
                if (auto go_nat = materialize_object(host, go_ref.value(), out_err, depth + 1);
                    go_nat) {
                    nat->owner_go = go_nat.value();
                    nat->name_utf8 = go_nat.value()->name_utf8;
                    nat->name_utf16 = go_nat.value()->name_utf16;
                    if (!go_nat.value()->transform) go_nat.value()->transform = nat;
                }
            }
        }
        for (const auto& ch_pptr : tr.children) {
            if (ch_pptr.path_id == 0) continue;
            if (auto ch_ref = assets_->resolve_pptr(*ref.file, ch_pptr); ch_ref) {
                if (auto ch_nat = materialize_object(host, ch_ref.value(), out_err, depth + 1);
                    ch_nat) {
                    ch_nat.value()->parent = nat;
                    nat->children.push_back(ch_nat.value());
                }
            }
        }
        return Result<NativeAssetObject*>::ok(nat);
    }

    if (cid == 114) {
        auto mb_r = decode_mono_behaviour_header(ref.payload, be);
        if (!mb_r) {
            return Result<NativeAssetObject*>::fail(mb_r.error().code, mb_r.error().message);
        }
        auto ms_r = assets_->resolve_mono_script(*ref.file, mb_r.value().script);
        if (!ms_r) {
            return Result<NativeAssetObject*>::fail(ms_r.error().code, ms_r.error().message);
        }
        const auto& ms = ms_r.value();
        const std::string asm_name =
            ms.assembly_name.empty() ? std::string("Assembly-CSharp") : ms.assembly_name;
        const auto cls = resolve_class(host, asm_name, ms.namespace_name, ms.class_name);
        if (cls == UNITAS_VM_HANDLE_NULL) {
            return Result<NativeAssetObject*>::fail(
                ErrorCode::NotFound, "Managed class not found: " + ms.namespace_name + "." +
                                         ms.class_name + " [" + asm_name + "]");
        }
        unitas_vm_object_t vm_obj = UNITAS_VM_HANDLE_NULL;
        if (host->vtable->create_object(host, cls, &vm_obj, out_err) != UNITAS_SCRIPT_OK) {
            return Result<NativeAssetObject*>::fail(ErrorCode::ScriptError,
                                                    "Failed to allocate script object");
        }
        // Run parameterless .ctor so inline field initializers execute on ScriptableObject /
        // MonoBehaviour subclasses.
        if (host->vtable->find_method && host->vtable->invoke_method) {
            unitas_vm_method_t ctor = UNITAS_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, cls, ".ctor", 0u, &ctor) == UNITAS_SCRIPT_OK &&
                ctor != UNITAS_VM_HANDLE_NULL) {
                char ctor_err[512] = {};
                unitas_error_buf_t cerr{ctor_err, sizeof(ctor_err)};
                if (host->vtable->invoke_method(host, ctor, vm_obj, 0u, nullptr, nullptr, &cerr) !=
                    UNITAS_SCRIPT_OK) {
                    log_message(LogLevel::Warning,
                                "Script .ctor warning for " + ms.class_name + ": " + ctor_err);
                }
            }
        }
        std::string obj_name = mb_r.value().name.empty() ? ms.name : mb_r.value().name;
        NativeAssetObject* nat = attach_native(host, vm_obj, cid, std::move(obj_name));
        nat->enabled = mb_r.value().enabled;
        nat->script_full_name =
            ms.namespace_name.empty() ? ms.class_name : (ms.namespace_name + "." + ms.class_name);
        (void)register_asset(nat);
        if (mb_r.value().custom_data_offset < ref.payload.size()) {
            deserialize_managed_fields(host, vm_obj, ref, mb_r.value().custom_data_offset,
                                       nat->script_full_name, out_err);
        }
        if (mb_r.value().game_object.path_id != 0) {
            if (auto go_ref = assets_->resolve_pptr(*ref.file, mb_r.value().game_object); go_ref) {
                if (auto go_nat = materialize_object(host, go_ref.value(), out_err, depth + 1);
                    go_nat) {
                    nat->owner_go = go_nat.value();
                    if (nat->name_utf8.empty()) {
                        nat->name_utf8 = go_nat.value()->name_utf8;
                        nat->name_utf16 = go_nat.value()->name_utf16;
                    }
                }
            }
        }
        return Result<NativeAssetObject*>::ok(nat);
    }

    unitas_vm_class_t fallback_cls = UNITAS_VM_HANDLE_NULL;
    if (cid == 20) fallback_cls = cls_camera_;
    else if (cid == 223) fallback_cls = cls_canvas_;
    else if (cid == 225) fallback_cls = cls_canvas_group_;
    else if (cid == 222) fallback_cls = cls_canvas_renderer_;
    else if (cid == 241) fallback_cls = cls_audio_mixer_;
    else if (cid == 243) fallback_cls = cls_audio_mixer_group_;
    else if (cid == 83) fallback_cls = cls_audio_clip_;
    else if (cid == 28) fallback_cls = cls_texture2d_;
    else if (cid == 213) fallback_cls = cls_sprite_;
    else fallback_cls = cls_component_;

    if (fallback_cls != UNITAS_VM_HANDLE_NULL) {
        unitas_vm_object_t vm_obj = UNITAS_VM_HANDLE_NULL;
        if (host->vtable->create_object(host, fallback_cls, &vm_obj, out_err) == UNITAS_SCRIPT_OK) {
            NativeAssetObject* nat = attach_native(host, vm_obj, cid, {});
            return register_asset(nat);
        }
    }

    return Result<NativeAssetObject*>::fail(
        ErrorCode::Unsupported, "Unmaterialized class_id=" + std::to_string(cid));
}

Result<void> UnityObjectBridge::register_icalls(unitas_script_host_t* host,
                                                AssetDatabase* assets,
                                                unitas_vm_assembly_t core_module_assembly) {
    if (!host || !host->vtable || !host->vtable->register_icall || !assets) {
        return Result<void>::fail(ErrorCode::InvalidArgument,
                                  "Invalid arguments to UnityObjectBridge::register_icalls");
    }
    assets_ = assets;
    core_module_ = core_module_assembly;

    data_path_utf16_ = utf8_to_utf16_basic(assets_->data_dir());
    streaming_assets_path_utf16_ =
        utf8_to_utf16_basic(assets_->data_dir() + "/StreamingAssets");
    const std::string tmp_base =
        (std::filesystem::temp_directory_path() / "unitas_runtime").string();
    persistent_data_path_utf16_ = utf8_to_utf16_basic(tmp_base + "/persistent");
    temp_cache_path_utf16_ = utf8_to_utf16_basic(tmp_base + "/cache");

    if (core_module_ != UNITAS_VM_HANDLE_NULL && host->vtable->find_class) {
        assemblies_.emplace("UnityEngine.CoreModule", core_module_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "TextAsset",
                                       &cls_text_asset_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "GameObject",
                                       &cls_game_object_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Transform",
                                       &cls_transform_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "RectTransform",
                                       &cls_rect_transform_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Component",
                                       &cls_component_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Camera", &cls_camera_);
        cls_canvas_ = resolve_class(host, "UnityEngine.UIModule", "UnityEngine", "Canvas");
        cls_canvas_group_ =
            resolve_class(host, "UnityEngine.UIModule", "UnityEngine", "CanvasGroup");
        cls_canvas_renderer_ =
            resolve_class(host, "UnityEngine.UIModule", "UnityEngine", "CanvasRenderer");
        cls_audio_mixer_ =
            resolve_class(host, "UnityEngine.AudioModule", "UnityEngine.Audio", "AudioMixer");
        cls_audio_mixer_group_ = resolve_class(host, "UnityEngine.AudioModule",
                                               "UnityEngine.Audio", "AudioMixerGroup");
        cls_audio_clip_ =
            resolve_class(host, "UnityEngine.AudioModule", "UnityEngine", "AudioClip");
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Texture2D",
                                       &cls_texture2d_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Sprite", &cls_sprite_);
    }

    auto obj_offset = [](void*, unitas_script_host_t*, uint32_t, const unitas_value_t*,
                         unitas_value_t* out_res, unitas_error_buf_t*) -> unitas_script_status_t {
        if (out_res) {
            out_res->kind = UNITAS_VAL_I32;
            out_res->as.i32 = static_cast<int32_t>(offsetof(NativeAssetObject, instance_id));
        }
        return UNITAS_SCRIPT_OK;
    };

    auto obj_main_thread = [](void*, unitas_script_host_t*, uint32_t, const unitas_value_t*,
                              unitas_value_t* out_res,
                              unitas_error_buf_t*) -> unitas_script_status_t {
        if (out_res) {
            out_res->kind = UNITAS_VAL_BOOL;
            out_res->as.b = 1;
        }
        return UNITAS_SCRIPT_OK;
    };

    auto obj_get_name = [](void* ud, unitas_script_host_t*, uint32_t argc,
                           const unitas_value_t* argv, unitas_value_t*,
                           unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2 || argv[0].kind != UNITAS_VAL_PTR || argv[1].kind != UNITAS_VAL_PTR ||
            !argv[1].as.ptr) {
            return UNITAS_SCRIPT_OK;
        }
        auto* span = static_cast<ManagedSpanWrapper*>(argv[1].as.ptr);
        if (const auto* nat = self->find_native(argv[0].as.ptr)) {
            span->begin = nat->name_utf16.data();
            span->length = static_cast<int32_t>(nat->name_utf16.size());
        } else {
            span->begin = nullptr;
            span->length = 0;
        }
        return UNITAS_SCRIPT_OK;
    };

    auto text_get_bytes = [](void* ud, unitas_script_host_t* h, uint32_t argc,
                             const unitas_value_t* argv, unitas_value_t* out_res,
                             unitas_error_buf_t* out_err) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 1 || argv[0].kind != UNITAS_VAL_PTR) {
            if (out_res) {
                out_res->kind = UNITAS_VAL_OBJECT;
                out_res->as.obj = UNITAS_VM_HANDLE_NULL;
            }
            return UNITAS_SCRIPT_OK;
        }
        const auto* nat = self->find_native(argv[0].as.ptr);
        if (argc >= 2 && argv[1].kind == UNITAS_VAL_PTR && argv[1].as.ptr) {
            auto* wrap = static_cast<BlittableArrayWrapper*>(argv[1].as.ptr);
            if (nat) {
                wrap->data = const_cast<uint8_t*>(nat->text_bytes.data());
                wrap->size = static_cast<int32_t>(nat->text_bytes.size());
                wrap->update_flags = 0;
            } else {
                wrap->data = nullptr;
                wrap->size = 0;
                wrap->update_flags = 0;
            }
            return UNITAS_SCRIPT_OK;
        }
        if (out_res) {
            out_res->kind = UNITAS_VAL_OBJECT;
            out_res->as.obj = UNITAS_VM_HANDLE_NULL;
            if (nat && h && h->vtable && h->vtable->create_byte_array) {
                unitas_vm_object_t arr = UNITAS_VM_HANDLE_NULL;
                if (h->vtable->create_byte_array(h, nat->text_bytes.data(),
                                                 nat->text_bytes.size(), &arr,
                                                 out_err) == UNITAS_SCRIPT_OK) {
                    out_res->as.obj = arr;
                }
            }
        }
        return UNITAS_SCRIPT_OK;
    };

    auto text_data_ptr = [](void* ud, unitas_script_host_t*, uint32_t argc,
                            const unitas_value_t* argv, unitas_value_t* out_res,
                            unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!out_res) return UNITAS_SCRIPT_OK;
        out_res->kind = UNITAS_VAL_PTR;
        out_res->as.ptr = nullptr;
        if (self && argc >= 1 && argv[0].kind == UNITAS_VAL_PTR) {
            if (const auto* nat = self->find_native(argv[0].as.ptr)) {
                out_res->as.ptr = const_cast<uint8_t*>(nat->text_bytes.data());
            }
        }
        return UNITAS_SCRIPT_OK;
    };

    auto text_data_size = [](void* ud, unitas_script_host_t*, uint32_t argc,
                             const unitas_value_t* argv, unitas_value_t* out_res,
                             unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!out_res) return UNITAS_SCRIPT_OK;
        out_res->kind = UNITAS_VAL_U64;
        out_res->as.u64 = 0u;
        if (self && argc >= 1 && argv[0].kind == UNITAS_VAL_PTR) {
            if (const auto* nat = self->find_native(argv[0].as.ptr)) {
                out_res->as.u64 = nat->text_bytes.size();
            }
        }
        return UNITAS_SCRIPT_OK;
    };

    auto resources_load = [](void* ud, unitas_script_host_t* h, uint32_t argc,
                             const unitas_value_t* argv, unitas_value_t* out_res,
                             unitas_error_buf_t* out_err) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = UNITAS_VAL_OBJECT;
            out_res->as.obj = UNITAS_VM_HANDLE_NULL;
        }
        if (!self || !self->assets_ || argc < 1 || argv[0].kind != UNITAS_VAL_UTF8_VIEW ||
            !argv[0].as.utf8.data) {
            return UNITAS_SCRIPT_OK;
        }
        const std::string key =
            to_lower_ascii(std::string_view(argv[0].as.utf8.data, argv[0].as.utf8.length));
        const unitas_vm_object_t req_type =
            (argc >= 2 && argv[1].kind == UNITAS_VAL_OBJECT) ? argv[1].as.obj
                                                             : UNITAS_VM_HANDLE_NULL;

        auto match_object = [&](const NativeAssetObject* root) -> unitas_vm_object_t {
            if (!root || !h->vtable->resolve_handle) return UNITAS_VM_HANDLE_NULL;
            auto matches = [&](const NativeAssetObject* cand) -> unitas_vm_object_t {
                if (!cand || cand->gc_handle == UNITAS_VM_HANDLE_NULL) return UNITAS_VM_HANDLE_NULL;
                unitas_vm_object_t obj = UNITAS_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, cand->gc_handle, &obj) != UNITAS_SCRIPT_OK ||
                    obj == UNITAS_VM_HANDLE_NULL) {
                    return UNITAS_VM_HANDLE_NULL;
                }
                if (req_type == UNITAS_VM_HANDLE_NULL || !h->vtable->is_instance_of_type) {
                    return obj;
                }
                int32_t ok = 0;
                if (h->vtable->is_instance_of_type(h, obj, req_type, &ok) == UNITAS_SCRIPT_OK &&
                    ok) {
                    return obj;
                }
                return UNITAS_VM_HANDLE_NULL;
            };

            if (const auto direct = matches(root); direct != UNITAS_VM_HANDLE_NULL) {
                return direct;
            }
            // Match Unity Resources.Load(path, typeof(T)) semantics: when the asset is a GameObject
            // prefab and T is a Component type, return the first assignable component.
            if (root->class_id == 1) {
                for (const auto* comp : root->components) {
                    if (const auto hit = matches(comp); hit != UNITAS_VM_HANDLE_NULL) {
                        return hit;
                    }
                }
            }
            return UNITAS_VM_HANDLE_NULL;
        };

        if (auto it = self->by_resource_key_.find(key); it != self->by_resource_key_.end()) {
            if (out_res) {
                out_res->as.obj = match_object(it->second);
            }
            return UNITAS_SCRIPT_OK;
        }

        auto ref_r = self->assets_->load_resource(key);
        if (!ref_r) {
            log_message(LogLevel::Warning, "Resources.Load miss: " + key);
            return UNITAS_SCRIPT_OK;
        }
        const auto& ref = ref_r.value();
        auto mat_r = self->materialize_object(h, ref, out_err, 0);
        if (!mat_r || !mat_r.value()) {
            log_message(LogLevel::Warning,
                        "Resources.Load unmaterialized class_id=" +
                            std::to_string(ref.object->class_id) + " key=" + key +
                            (mat_r ? "" : (" (" + mat_r.error().message + ")")));
            return UNITAS_SCRIPT_OK;
        }
        NativeAssetObject* nat = mat_r.value();
        self->by_resource_key_.emplace(key, nat);
        const unitas_vm_object_t matched = match_object(nat);
        log_message(LogLevel::Info,
                    "Resources.Load ok: " + key + " class_id=" + std::to_string(nat->class_id) +
                        " name=" + nat->name_utf8 +
                        (nat->class_id == 49
                             ? (" (" + std::to_string(nat->text_bytes.size()) + " bytes)")
                             : nat->class_id == 1
                                   ? (" (comps=" + std::to_string(nat->components.size()) +
                                      ", matched=" + (matched ? "1" : "0") + ")")
                                   : ""));
        if (out_res) {
            out_res->as.obj = matched;
        }
        return UNITAS_SCRIPT_OK;
    };

    auto json_from_internal = [](void*, unitas_script_host_t* h, uint32_t argc,
                                 const unitas_value_t* argv, unitas_value_t* out_res,
                                 unitas_error_buf_t* out_err) -> unitas_script_status_t {
        if (out_res) {
            out_res->kind = UNITAS_VAL_OBJECT;
            out_res->as.obj = UNITAS_VM_HANDLE_NULL;
        }
        if (!h || argc < 3 || argv[0].kind != UNITAS_VAL_UTF8_VIEW || !argv[0].as.utf8.data) {
            return UNITAS_SCRIPT_OK;
        }
        unitas_vm_object_t target =
            (argv[1].kind == UNITAS_VAL_OBJECT) ? argv[1].as.obj : UNITAS_VM_HANDLE_NULL;
        if (target == UNITAS_VM_HANDLE_NULL && argv[2].kind == UNITAS_VAL_OBJECT &&
            argv[2].as.obj != UNITAS_VM_HANDLE_NULL && h->vtable->create_object_from_type) {
            const auto st =
                h->vtable->create_object_from_type(h, argv[2].as.obj, &target, out_err);
            if (st != UNITAS_SCRIPT_OK) {
                return st;
            }
        }
        if (target != UNITAS_VM_HANDLE_NULL) {
            const std::string_view json(argv[0].as.utf8.data, argv[0].as.utf8.length);
            SimpleJsonPopulator pop(json, h, target);
            (void)pop.populate_object(out_err);
            log_message(LogLevel::Info, "JsonUtility.FromJsonInternal ok (" +
                                            std::to_string(json.size()) + " bytes)");
        }
        if (out_res) {
            out_res->kind = UNITAS_VAL_OBJECT;
            out_res->as.obj = target;
        }
        return UNITAS_SCRIPT_OK;
    };

    auto so_create_from_type = [](void* ud, unitas_script_host_t* h, uint32_t argc,
                                  const unitas_value_t* argv, unitas_value_t* out_res,
                                  unitas_error_buf_t* out_err) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = UNITAS_VAL_OBJECT;
            out_res->as.obj = UNITAS_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 1 || argv[0].kind != UNITAS_VAL_OBJECT ||
            argv[0].as.obj == UNITAS_VM_HANDLE_NULL || !h->vtable->create_object_from_type) {
            return UNITAS_SCRIPT_OK;
        }
        unitas_vm_object_t vm_obj = UNITAS_VM_HANDLE_NULL;
        const auto st = h->vtable->create_object_from_type(h, argv[0].as.obj, &vm_obj, out_err);
        if (st != UNITAS_SCRIPT_OK) {
            return st;
        }
        NativeAssetObject* nat = self->attach_native(h, vm_obj, 114, {});
        (void)nat;
        if (out_res) {
            out_res->as.obj = vm_obj;
        }
        return UNITAS_SCRIPT_OK;
    };

    auto so_attach_native = [](void* ud, unitas_script_host_t* h, uint32_t argc,
                               const unitas_value_t* argv, unitas_value_t*,
                               unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != UNITAS_VAL_OBJECT ||
            argv[0].as.obj == UNITAS_VM_HANDLE_NULL) {
            return UNITAS_SCRIPT_OK;
        }
        (void)self->attach_native(h, argv[0].as.obj, 114, {});
        return UNITAS_SCRIPT_OK;
    };

    auto debug_internal_log = [](void*, unitas_script_host_t*, uint32_t argc,
                                 const unitas_value_t* argv, unitas_value_t*,
                                 unitas_error_buf_t*) -> unitas_script_status_t {
        // Unity 6000.x: Internal_Log_Injected(LogType level, LogOption logOptions,
        //   ref ManagedSpanWrapper msg, IntPtr obj)
        const int32_t log_type =
            (argc >= 1 && (argv[0].kind == UNITAS_VAL_I32 || argv[0].kind == UNITAS_VAL_OBJECT))
                ? static_cast<int32_t>(argv[0].as.u64 & 0xFFFFFFFFu)
                : 3;
        std::string text;
        if (argc >= 3 && argv[2].kind == UNITAS_VAL_UTF8_VIEW && argv[2].as.utf8.data) {
            text.assign(argv[2].as.utf8.data, argv[2].as.utf8.length);
        } else if (argc >= 3 && argv[2].kind == UNITAS_VAL_PTR && argv[2].as.ptr) {
            const auto* span = static_cast<const ManagedSpanWrapper*>(argv[2].as.ptr);
            if (span->begin && span->length > 0) {
                const auto* u16 = static_cast<const char16_t*>(span->begin);
                text.reserve(static_cast<size_t>(span->length));
                for (int32_t i = 0; i < span->length; ++i) {
                    const uint16_t c = static_cast<uint16_t>(u16[i]);
                    if (c < 0x80u) text.push_back(static_cast<char>(c));
                    else if (c < 0x800u) {
                        text.push_back(static_cast<char>(0xC0u | (c >> 6u)));
                        text.push_back(static_cast<char>(0x80u | (c & 0x3Fu)));
                    } else {
                        text.push_back(static_cast<char>(0xE0u | (c >> 12u)));
                        text.push_back(static_cast<char>(0x80u | ((c >> 6u) & 0x3Fu)));
                        text.push_back(static_cast<char>(0x80u | (c & 0x3Fu)));
                    }
                }
            }
        }
        // Fallback: if Unity passes (LogType, LogOption, msg, obj), note empty string cleanly.
        const LogLevel lvl = (log_type == 0 || log_type == 1 || log_type == 4) ? LogLevel::Error
                             : (log_type == 2)                                 ? LogLevel::Warning
                                                                               : LogLevel::Info;
        log_message(lvl, "[Unity] " + text);
        return UNITAS_SCRIPT_OK;
    };

    auto awaitable_wireup = [](void*, unitas_script_host_t*, uint32_t, const unitas_value_t*,
                               unitas_value_t*, unitas_error_buf_t*) -> unitas_script_status_t {
        // Unitas drives Awaitable.OnUpdate() / OnEndOfFrame() explicitly from the frame loop.
        return UNITAS_SCRIPT_OK;
    };

    auto obj_clone_single = [](void* ud, unitas_script_host_t* h, uint32_t argc,
                               const unitas_value_t* argv, unitas_value_t* out_res,
                               unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = UNITAS_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || argv[0].kind != UNITAS_VAL_PTR) {
            return UNITAS_SCRIPT_OK;
        }
        if (const auto* nat = self->find_native(argv[0].as.ptr)) {
            // Unity 6's Internal_CloneSingle_Injected returns IntPtr decoded by
            // UnmarshalUnityObject via GCHandle.FromIntPtr -> Target.
            if (nat->gc_handle != UNITAS_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr) {
                void* gc_ptr = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, nat->gc_handle, &gc_ptr) ==
                        UNITAS_SCRIPT_OK &&
                    out_res) {
                    out_res->as.ptr = gc_ptr;
                }
            }
        }
        return UNITAS_SCRIPT_OK;
    };

    auto app_get_platform = [](void*, unitas_script_host_t*, uint32_t, const unitas_value_t*,
                               unitas_value_t* out_res,
                               unitas_error_buf_t*) -> unitas_script_status_t {
        if (out_res) {
            out_res->kind = UNITAS_VAL_I32;
#if defined(__APPLE__)
#if TARGET_OS_IPHONE
            out_res->as.i32 = 8; // RuntimePlatform.IPhonePlayer
#else
            out_res->as.i32 = 1; // RuntimePlatform.OSXPlayer
#endif
#elif defined(_WIN32)
            out_res->as.i32 = 2; // RuntimePlatform.WindowsPlayer
#elif defined(__ANDROID__)
            out_res->as.i32 = 11; // RuntimePlatform.Android
#else
            out_res->as.i32 = 13; // RuntimePlatform.LinuxPlayer
#endif
        }
        return UNITAS_SCRIPT_OK;
    };

    auto app_get_is_playing = [](void*, unitas_script_host_t*, uint32_t, const unitas_value_t*,
                                 unitas_value_t* out_res,
                                 unitas_error_buf_t*) -> unitas_script_status_t {
        if (out_res) {
            out_res->kind = UNITAS_VAL_BOOL;
            out_res->as.b = 1;
        }
        return UNITAS_SCRIPT_OK;
    };

    auto app_get_data_path = [](void* ud, unitas_script_host_t*, uint32_t argc,
                                const unitas_value_t* argv, unitas_value_t*,
                                unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == UNITAS_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = self->data_path_utf16_.data();
            span->length = static_cast<int32_t>(self->data_path_utf16_.size());
        }
        return UNITAS_SCRIPT_OK;
    };
    auto app_get_streaming_path = [](void* ud, unitas_script_host_t*, uint32_t argc,
                                     const unitas_value_t* argv, unitas_value_t*,
                                     unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == UNITAS_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = self->streaming_assets_path_utf16_.data();
            span->length = static_cast<int32_t>(self->streaming_assets_path_utf16_.size());
        }
        return UNITAS_SCRIPT_OK;
    };
    auto app_get_persistent_path = [](void* ud, unitas_script_host_t*, uint32_t argc,
                                      const unitas_value_t* argv, unitas_value_t*,
                                      unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == UNITAS_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = self->persistent_data_path_utf16_.data();
            span->length = static_cast<int32_t>(self->persistent_data_path_utf16_.size());
        }
        return UNITAS_SCRIPT_OK;
    };
    auto app_get_temp_path = [](void* ud, unitas_script_host_t*, uint32_t argc,
                                const unitas_value_t* argv, unitas_value_t*,
                                unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == UNITAS_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = self->temp_cache_path_utf16_.data();
            span->length = static_cast<int32_t>(self->temp_cache_path_utf16_.size());
        }
        return UNITAS_SCRIPT_OK;
    };

    auto app_get_is_editor = [](void*, unitas_script_host_t*, uint32_t, const unitas_value_t*,
                                unitas_value_t* out_res,
                                unitas_error_buf_t*) -> unitas_script_status_t {
        if (out_res) {
            out_res->kind = UNITAS_VAL_BOOL;
            out_res->as.b = 0;
        }
        return UNITAS_SCRIPT_OK;
    };

    auto go_internal_create = [](void* ud, unitas_script_host_t* h, uint32_t argc,
                                 const unitas_value_t* argv, unitas_value_t*,
                                 unitas_error_buf_t* out_err) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != UNITAS_VAL_OBJECT ||
            argv[0].as.obj == UNITAS_VM_HANDLE_NULL) {
            return UNITAS_SCRIPT_OK;
        }
        std::string name;
        if (argc >= 2 && argv[1].kind == UNITAS_VAL_UTF8_VIEW && argv[1].as.utf8.data) {
            name.assign(argv[1].as.utf8.data, argv[1].as.utf8.length);
        }
        NativeAssetObject* go_nat = self->attach_native(h, argv[0].as.obj, 1, name);
        if (self->cls_transform_ != UNITAS_VM_HANDLE_NULL && h->vtable->create_object) {
            unitas_vm_object_t tr_obj = UNITAS_VM_HANDLE_NULL;
            if (h->vtable->create_object(h, self->cls_transform_, &tr_obj, out_err) ==
                    UNITAS_SCRIPT_OK &&
                tr_obj != UNITAS_VM_HANDLE_NULL) {
                NativeAssetObject* tr_nat = self->attach_native(h, tr_obj, 4, name);
                tr_nat->owner_go = go_nat;
                go_nat->transform = tr_nat;
                go_nat->components.push_back(tr_nat);
            }
        }
        log_message(LogLevel::Info, "GameObject.Internal_CreateGameObject ok: " + name);
        return UNITAS_SCRIPT_OK;
    };

    auto go_add_component = [](void* ud, unitas_script_host_t* h, uint32_t argc,
                               const unitas_value_t* argv, unitas_value_t* out_res,
                               unitas_error_buf_t* out_err) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = UNITAS_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 2 || argv[0].kind != UNITAS_VAL_PTR ||
            argv[1].kind != UNITAS_VAL_OBJECT || argv[1].as.obj == UNITAS_VM_HANDLE_NULL ||
            !h->vtable->create_object_from_type) {
            return UNITAS_SCRIPT_OK;
        }
        NativeAssetObject* go_nat = self->find_native_mut(argv[0].as.ptr);
        if (!go_nat) {
            return UNITAS_SCRIPT_OK;
        }
        unitas_vm_object_t comp_obj = UNITAS_VM_HANDLE_NULL;
        const auto st = h->vtable->create_object_from_type(h, argv[1].as.obj, &comp_obj, out_err);
        if (st != UNITAS_SCRIPT_OK || comp_obj == UNITAS_VM_HANDLE_NULL) {
            return st;
        }
        NativeAssetObject* comp_nat = self->attach_native(h, comp_obj, 114, go_nat->name_utf8);
        comp_nat->owner_go = go_nat;
        go_nat->components.push_back(comp_nat);
        if (comp_nat->gc_handle != UNITAS_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr &&
            out_res) {
            void* gc_ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, comp_nat->gc_handle, &gc_ptr) ==
                UNITAS_SCRIPT_OK) {
                out_res->as.ptr = gc_ptr;
            }
        }
        return UNITAS_SCRIPT_OK;
    };

    auto obj_dont_destroy_on_load = [](void*, unitas_script_host_t*, uint32_t,
                                       const unitas_value_t*, unitas_value_t*,
                                       unitas_error_buf_t*) -> unitas_script_status_t {
        return UNITAS_SCRIPT_OK;
    };

    auto quality_active_color_space = [](void*, unitas_script_host_t*, uint32_t,
                                         const unitas_value_t*, unitas_value_t* out_res,
                                         unitas_error_buf_t*) -> unitas_script_status_t {
        if (out_res) {
            out_res->kind = UNITAS_VAL_I32;
            out_res->as.i32 = 0; // ColorSpace.Gamma (public UnityEngine.ColorSpace enum)
        }
        return UNITAS_SCRIPT_OK;
    };

    auto gfx_rt_format = [](void*, unitas_script_host_t*, uint32_t argc, const unitas_value_t* argv,
                            unitas_value_t* out_res,
                            unitas_error_buf_t*) -> unitas_script_status_t {
        // Public UnityEngine.Experimental.Rendering.GraphicsFormat values (minimal subset):
        //   None=0, R8G8B8A8_SRGB=4, R8G8B8A8_UNorm=8, R16G16B16A16_SFloat=48.
        const int32_t rt_fmt =
            (argc >= 1 && (argv[0].kind == UNITAS_VAL_I32 || argv[0].kind == UNITAS_VAL_U32))
                ? argv[0].as.i32
                : 0;
        const bool is_srgb = (argc >= 2 && argv[1].kind == UNITAS_VAL_BOOL && argv[1].as.b != 0);
        if (out_res) {
            out_res->kind = UNITAS_VAL_I32;
            if (rt_fmt == 1) out_res->as.i32 = 0;               // Depth -> None
            else if (rt_fmt == 2) out_res->as.i32 = 48;         // ARGBHalf -> R16G16B16A16_SFloat
            else out_res->as.i32 = is_srgb ? 4 : 8;             // ARGB32/Default -> RGBA8
        }
        return UNITAS_SCRIPT_OK;
    };

    auto sysinfo_compatible_fmt = [](void*, unitas_script_host_t*, uint32_t argc,
                                     const unitas_value_t* argv, unitas_value_t* out_res,
                                     unitas_error_buf_t*) -> unitas_script_status_t {
        if (out_res) {
            out_res->kind = UNITAS_VAL_I32;
            out_res->as.i32 =
                (argc >= 1 && (argv[0].kind == UNITAS_VAL_I32 || argv[0].kind == UNITAS_VAL_U32))
                    ? argv[0].as.i32
                    : 8; // R8G8B8A8_UNorm
        }
        return UNITAS_SCRIPT_OK;
    };

    auto gfx_depth_from_bits = [](void*, unitas_script_host_t*, uint32_t argc,
                                  const unitas_value_t* argv, unitas_value_t* out_res,
                                  unitas_error_buf_t*) -> unitas_script_status_t {
        const int32_t bits =
            (argc >= 1 && (argv[0].kind == UNITAS_VAL_I32 || argv[0].kind == UNITAS_VAL_U32))
                ? argv[0].as.i32
                : 0;
        if (out_res) {
            out_res->kind = UNITAS_VAL_I32;
            if (bits <= 0) out_res->as.i32 = 0;         // GraphicsFormat.None
            else if (bits <= 16) out_res->as.i32 = 90;  // D16_UNorm
            else if (bits <= 24) out_res->as.i32 = 93;  // D24_UNorm_S8_UInt
            else out_res->as.i32 = 94;                  // D32_SFloat_S8_UInt
        }
        return UNITAS_SCRIPT_OK;
    };

    auto sysinfo_format_supported = [](void*, unitas_script_host_t*, uint32_t,
                                       const unitas_value_t*, unitas_value_t* out_res,
                                       unitas_error_buf_t*) -> unitas_script_status_t {
        if (out_res) {
            out_res->kind = UNITAS_VAL_BOOL;
            out_res->as.b = 1;
        }
        return UNITAS_SCRIPT_OK;
    };

    auto rt_internal_create = [](void* ud, unitas_script_host_t* h, uint32_t argc,
                                 const unitas_value_t* argv, unitas_value_t*,
                                 unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1 && argv[0].kind == UNITAS_VAL_OBJECT &&
            argv[0].as.obj != UNITAS_VM_HANDLE_NULL) {
            (void)self->attach_native(h, argv[0].as.obj, 84, "RenderTexture");
        }
        return UNITAS_SCRIPT_OK;
    };

    auto rt_set_width = [](void* ud, unitas_script_host_t*, uint32_t argc,
                           const unitas_value_t* argv, unitas_value_t*,
                           unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[0].kind == UNITAS_VAL_PTR) {
            if (auto* nat = self->find_native_mut(argv[0].as.ptr)) nat->rt_width = argv[1].as.i32;
        }
        return UNITAS_SCRIPT_OK;
    };
    auto rt_get_width = [](void* ud, unitas_script_host_t*, uint32_t argc,
                           const unitas_value_t* argv, unitas_value_t* out_res,
                           unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = UNITAS_VAL_I32;
            const auto* nat = (self && argc >= 1 && argv[0].kind == UNITAS_VAL_PTR)
                                  ? self->find_native(argv[0].as.ptr)
                                  : nullptr;
            out_res->as.i32 = nat ? nat->rt_width : 0;
        }
        return UNITAS_SCRIPT_OK;
    };
    auto rt_set_height = [](void* ud, unitas_script_host_t*, uint32_t argc,
                            const unitas_value_t* argv, unitas_value_t*,
                            unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[0].kind == UNITAS_VAL_PTR) {
            if (auto* nat = self->find_native_mut(argv[0].as.ptr)) nat->rt_height = argv[1].as.i32;
        }
        return UNITAS_SCRIPT_OK;
    };
    auto rt_get_height = [](void* ud, unitas_script_host_t*, uint32_t argc,
                            const unitas_value_t* argv, unitas_value_t* out_res,
                            unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = UNITAS_VAL_I32;
            const auto* nat = (self && argc >= 1 && argv[0].kind == UNITAS_VAL_PTR)
                                  ? self->find_native(argv[0].as.ptr)
                                  : nullptr;
            out_res->as.i32 = nat ? nat->rt_height : 0;
        }
        return UNITAS_SCRIPT_OK;
    };
    auto rt_set_gfx_fmt = [](void* ud, unitas_script_host_t*, uint32_t argc,
                             const unitas_value_t* argv, unitas_value_t*,
                             unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[0].kind == UNITAS_VAL_PTR) {
            if (auto* nat = self->find_native_mut(argv[0].as.ptr)) {
                nat->rt_graphics_format = argv[1].as.i32;
            }
        }
        return UNITAS_SCRIPT_OK;
    };
    auto rt_set_depth_fmt = [](void* ud, unitas_script_host_t*, uint32_t argc,
                               const unitas_value_t* argv, unitas_value_t*,
                               unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[0].kind == UNITAS_VAL_PTR) {
            if (auto* nat = self->find_native_mut(argv[0].as.ptr)) {
                nat->rt_depth_format = argv[1].as.i32;
            }
        }
        return UNITAS_SCRIPT_OK;
    };
    auto rt_set_mip_count = [](void* ud, unitas_script_host_t*, uint32_t argc,
                               const unitas_value_t* argv, unitas_value_t*,
                               unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[0].kind == UNITAS_VAL_PTR) {
            if (auto* nat = self->find_native_mut(argv[0].as.ptr)) {
                nat->rt_mip_count = argv[1].as.i32;
            }
        }
        return UNITAS_SCRIPT_OK;
    };
    auto rt_noop = [](void*, unitas_script_host_t*, uint32_t, const unitas_value_t*,
                      unitas_value_t*, unitas_error_buf_t*) -> unitas_script_status_t {
        return UNITAS_SCRIPT_OK;
    };
    auto rt_true = [](void*, unitas_script_host_t*, uint32_t, const unitas_value_t*,
                      unitas_value_t* out_res, unitas_error_buf_t*) -> unitas_script_status_t {
        if (out_res) {
            out_res->kind = UNITAS_VAL_BOOL;
            out_res->as.b = 1;
        }
        return UNITAS_SCRIPT_OK;
    };

    auto gfx_is_srgb = [](void*, unitas_script_host_t*, uint32_t argc, const unitas_value_t* argv,
                          unitas_value_t* out_res,
                          unitas_error_buf_t*) -> unitas_script_status_t {
        const int32_t fmt =
            (argc >= 1 && (argv[0].kind == UNITAS_VAL_I32 || argv[0].kind == UNITAS_VAL_U32))
                ? argv[0].as.i32
                : 0;
        if (out_res) {
            out_res->kind = UNITAS_VAL_BOOL;
            out_res->as.b = (fmt == 4) ? 1 : 0; // R8G8B8A8_SRGB
        }
        return UNITAS_SCRIPT_OK;
    };

    auto bindings_free = [](void*, unitas_script_host_t*, uint32_t, const unitas_value_t*,
                            unitas_value_t*, unitas_error_buf_t*) -> unitas_script_status_t {
        // OutStringMarshaller calls Free() on ManagedSpanWrapper buffers; Unitas owns those
        // UTF-16 buffers inside NativeAssetObject / UnityObjectBridge.
        return UNITAS_SCRIPT_OK;
    };

    auto go_get_transform_inj = [](void* ud, unitas_script_host_t* h, uint32_t argc,
                                   const unitas_value_t* argv, unitas_value_t* out_res,
                                   unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = UNITAS_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || argv[0].kind != UNITAS_VAL_PTR) return UNITAS_SCRIPT_OK;
        const auto* nat = self->find_native(argv[0].as.ptr);
        const auto* tr = nat ? (nat->transform ? nat->transform : nat) : nullptr;
        if (tr && tr->gc_handle != UNITAS_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr &&
            out_res) {
            void* p = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, tr->gc_handle, &p) == UNITAS_SCRIPT_OK) {
                out_res->as.ptr = p;
            }
        }
        return UNITAS_SCRIPT_OK;
    };

    auto go_get_transform = [](void* ud, unitas_script_host_t* h, uint32_t argc,
                               const unitas_value_t* argv, unitas_value_t* out_res,
                               unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = UNITAS_VAL_OBJECT;
            out_res->as.obj = UNITAS_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 1) return UNITAS_SCRIPT_OK;
        void* cached = (argv[0].kind == UNITAS_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!cached && argv[0].kind == UNITAS_VAL_OBJECT && argv[0].as.obj &&
            h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
        }
        const auto* nat = self->find_native(cached);
        const auto* tr = nat ? nat->transform : nullptr;
        if (tr && tr->gc_handle != UNITAS_VM_HANDLE_NULL && h->vtable->resolve_handle && out_res) {
            unitas_vm_object_t obj = UNITAS_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, tr->gc_handle, &obj) == UNITAS_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return UNITAS_SCRIPT_OK;
    };

    auto comp_get_game_object_inj = [](void* ud, unitas_script_host_t* h, uint32_t argc,
                                       const unitas_value_t* argv, unitas_value_t* out_res,
                                       unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = UNITAS_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || argv[0].kind != UNITAS_VAL_PTR) return UNITAS_SCRIPT_OK;
        const auto* nat = self->find_native(argv[0].as.ptr);
        const auto* go = nat ? (nat->class_id == 1 ? nat : nat->owner_go) : nullptr;
        if (go && go->gc_handle != UNITAS_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr &&
            out_res) {
            void* p = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, go->gc_handle, &p) == UNITAS_SCRIPT_OK) {
                out_res->as.ptr = p;
            }
        }
        return UNITAS_SCRIPT_OK;
    };

    auto go_set_active = [](void* ud, unitas_script_host_t* h, uint32_t argc,
                            const unitas_value_t* argv, unitas_value_t*,
                            unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2) return UNITAS_SCRIPT_OK;
        void* cached = (argv[0].kind == UNITAS_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!cached && argv[0].kind == UNITAS_VAL_OBJECT && argv[0].as.obj &&
            h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
        }
        if (auto* nat = self->find_native_mut(cached)) {
            nat->active_self = (argv[1].as.b != 0);
        }
        return UNITAS_SCRIPT_OK;
    };

    auto go_get_active = [](void* ud, unitas_script_host_t* h, uint32_t argc,
                            const unitas_value_t* argv, unitas_value_t* out_res,
                            unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool active = true;
        if (self && h && argc >= 1) {
            void* cached = (argv[0].kind == UNITAS_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!cached && argv[0].kind == UNITAS_VAL_OBJECT && argv[0].as.obj &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
            }
            if (const auto* nat = self->find_native(cached)) {
                active = nat->active_self;
            }
        }
        if (out_res) {
            out_res->kind = UNITAS_VAL_BOOL;
            out_res->as.b = active ? 1 : 0;
        }
        return UNITAS_SCRIPT_OK;
    };

    auto tr_set_parent = [](void* ud, unitas_script_host_t* h, uint32_t argc,
                            const unitas_value_t* argv, unitas_value_t*,
                            unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2) return UNITAS_SCRIPT_OK;
        auto get_nat = [&](const unitas_value_t& v) -> NativeAssetObject* {
            void* cached = (v.kind == UNITAS_VAL_PTR) ? v.as.ptr : nullptr;
            if (!cached && v.kind == UNITAS_VAL_OBJECT && v.as.obj && h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, v.as.obj, "m_CachedPtr", &cached);
            }
            return self->find_native_mut(cached);
        };
        NativeAssetObject* child = get_nat(argv[0]);
        NativeAssetObject* new_parent = get_nat(argv[1]);
        if (child && child != new_parent) {
            if (child->parent) {
                auto& siblings = child->parent->children;
                siblings.erase(std::remove(siblings.begin(), siblings.end(), child), siblings.end());
            }
            child->parent = new_parent;
            if (new_parent) {
                new_parent->children.push_back(child);
            }
        }
        return UNITAS_SCRIPT_OK;
    };

    auto tr_set_vec3 = [](void* ud, unitas_script_host_t*, uint32_t argc,
                          const unitas_value_t* argv, unitas_value_t*,
                          unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[0].kind == UNITAS_VAL_PTR &&
            argv[1].kind == UNITAS_VAL_PTR && argv[1].as.ptr) {
            if (auto* nat = self->find_native_mut(argv[0].as.ptr)) {
                std::memcpy(&nat->local_position, argv[1].as.ptr, sizeof(Vec3));
            }
        }
        return UNITAS_SCRIPT_OK;
    };
    auto tr_get_vec3 = [](void* ud, unitas_script_host_t*, uint32_t argc,
                          const unitas_value_t* argv, unitas_value_t*,
                          unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[0].kind == UNITAS_VAL_PTR &&
            argv[1].kind == UNITAS_VAL_PTR && argv[1].as.ptr) {
            const Vec3 pos = (self->find_native(argv[0].as.ptr))
                                 ? self->find_native(argv[0].as.ptr)->local_position
                                 : Vec3::zero();
            std::memcpy(argv[1].as.ptr, &pos, sizeof(Vec3));
        }
        return UNITAS_SCRIPT_OK;
    };
    auto tr_set_quat = [](void* ud, unitas_script_host_t*, uint32_t argc,
                          const unitas_value_t* argv, unitas_value_t*,
                          unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[0].kind == UNITAS_VAL_PTR &&
            argv[1].kind == UNITAS_VAL_PTR && argv[1].as.ptr) {
            if (auto* nat = self->find_native_mut(argv[0].as.ptr)) {
                std::memcpy(&nat->local_rotation, argv[1].as.ptr, sizeof(Quat));
            }
        }
        return UNITAS_SCRIPT_OK;
    };
    auto tr_get_quat = [](void* ud, unitas_script_host_t*, uint32_t argc,
                          const unitas_value_t* argv, unitas_value_t*,
                          unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[0].kind == UNITAS_VAL_PTR &&
            argv[1].kind == UNITAS_VAL_PTR && argv[1].as.ptr) {
            const Quat rot = (self->find_native(argv[0].as.ptr))
                                 ? self->find_native(argv[0].as.ptr)->local_rotation
                                 : Quat::identity();
            std::memcpy(argv[1].as.ptr, &rot, sizeof(Quat));
        }
        return UNITAS_SCRIPT_OK;
    };
    auto tr_set_scale = [](void* ud, unitas_script_host_t*, uint32_t argc,
                           const unitas_value_t* argv, unitas_value_t*,
                           unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[0].kind == UNITAS_VAL_PTR &&
            argv[1].kind == UNITAS_VAL_PTR && argv[1].as.ptr) {
            if (auto* nat = self->find_native_mut(argv[0].as.ptr)) {
                std::memcpy(&nat->local_scale, argv[1].as.ptr, sizeof(Vec3));
            }
        }
        return UNITAS_SCRIPT_OK;
    };
    auto tr_get_scale = [](void* ud, unitas_script_host_t*, uint32_t argc,
                           const unitas_value_t* argv, unitas_value_t*,
                           unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[0].kind == UNITAS_VAL_PTR &&
            argv[1].kind == UNITAS_VAL_PTR && argv[1].as.ptr) {
            const Vec3 sc = (self->find_native(argv[0].as.ptr))
                                ? self->find_native(argv[0].as.ptr)->local_scale
                                : Vec3::one();
            std::memcpy(argv[1].as.ptr, &sc, sizeof(Vec3));
        }
        return UNITAS_SCRIPT_OK;
    };
    auto tr_get_parent_inj = [](void* ud, unitas_script_host_t* h, uint32_t argc,
                                const unitas_value_t* argv, unitas_value_t* out_res,
                                unitas_error_buf_t*) -> unitas_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = UNITAS_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || argv[0].kind != UNITAS_VAL_PTR) return UNITAS_SCRIPT_OK;
        const auto* nat = self->find_native(argv[0].as.ptr);
        const auto* p = nat ? nat->parent : nullptr;
        if (p && p->gc_handle != UNITAS_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr &&
            out_res) {
            void* ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, p->gc_handle, &ptr) == UNITAS_SCRIPT_OK) {
                out_res->as.ptr = ptr;
            }
        }
        return UNITAS_SCRIPT_OK;
    };

    auto tr_noop = [](void*, unitas_script_host_t*, uint32_t, const unitas_value_t*,
                      unitas_value_t*, unitas_error_buf_t*) -> unitas_script_status_t {
        return UNITAS_SCRIPT_OK;
    };

    struct Binding {
        const char* sig;
        unitas_icall_fn fn;
    };
    const Binding bindings[] = {
        {"UnityEngine.Object::GetOffsetOfInstanceIDInCPlusPlusObject", obj_offset},
        {"UnityEngine.Object::CurrentThreadIsMainThread", obj_main_thread},
        {"UnityEngine.Object::GetName_Injected", obj_get_name},
        {"UnityEngine.Object::Internal_CloneSingle_Injected", obj_clone_single},
        {"UnityEngine.Object::DontDestroyOnLoad_Injected", obj_dont_destroy_on_load},
        {"UnityEngine.GameObject::Internal_CreateGameObject", go_internal_create},
        {"UnityEngine.GameObject::Internal_AddComponentWithType_Injected", go_add_component},
        {"UnityEngine.GameObject::get_transform", go_get_transform},
        {"UnityEngine.GameObject::get_transform_Injected", go_get_transform_inj},
        {"UnityEngine.GameObject::SetActive", go_set_active},
        {"UnityEngine.GameObject::SetActive_Injected", go_set_active},
        {"UnityEngine.GameObject::get_activeSelf_Injected", go_get_active},
        {"UnityEngine.GameObject::get_activeInHierarchy", go_get_active},
        {"UnityEngine.GameObject::get_activeInHierarchy_Injected", go_get_active},
        {"UnityEngine.Component::get_transform_Injected", go_get_transform_inj},
        {"UnityEngine.Component::get_gameObject_Injected", comp_get_game_object_inj},
        {"UnityEngine.Transform::SetParent", tr_set_parent},
        {"UnityEngine.Transform::SetParent_Injected", tr_set_parent},
        {"UnityEngine.Transform::get_parent_Injected", tr_get_parent_inj},
        {"UnityEngine.Transform::set_localPosition", tr_noop},
        {"UnityEngine.Transform::set_localPosition_Injected", tr_set_vec3},
        {"UnityEngine.Transform::get_localPosition_Injected", tr_get_vec3},
        {"UnityEngine.Transform::set_position_Injected", tr_set_vec3},
        {"UnityEngine.Transform::get_position", tr_noop},
        {"UnityEngine.Transform::get_position_Injected", tr_get_vec3},
        {"UnityEngine.Transform::set_rotation_Injected", tr_set_quat},
        {"UnityEngine.Transform::get_rotation_Injected", tr_get_quat},
        {"UnityEngine.Transform::set_localRotation_Injected", tr_set_quat},
        {"UnityEngine.Transform::get_localRotation_Injected", tr_get_quat},
        {"UnityEngine.Transform::set_localScale_Injected", tr_set_scale},
        {"UnityEngine.Transform::get_localScale_Injected", tr_get_scale},
        {"UnityEngine.Object::Destroy", tr_noop},
        {"UnityEngine.QualitySettings::get_activeColorSpace", quality_active_color_space},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetGraphicsFormat_Native_RenderTextureFormat",
         gfx_rt_format},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::GetDepthStencilFormatFromBitsLegacy_Native",
         gfx_depth_from_bits},
        {"UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsSRGBFormat", gfx_is_srgb},
        {"UnityEngine.SystemInfo::GetCompatibleFormat", sysinfo_compatible_fmt},
        {"UnityEngine.SystemInfo::IsFormatSupported", sysinfo_format_supported},
        {"UnityEngine.RenderTexture::Internal_Create", rt_internal_create},
        {"UnityEngine.RenderTexture::set_width_Injected", rt_set_width},
        {"UnityEngine.RenderTexture::get_width_Injected", rt_get_width},
        {"UnityEngine.RenderTexture::set_height_Injected", rt_set_height},
        {"UnityEngine.RenderTexture::get_height_Injected", rt_get_height},
        {"UnityEngine.RenderTexture::set_graphicsFormat_Injected", rt_set_gfx_fmt},
        {"UnityEngine.RenderTexture::SetColorFormat_Injected", rt_set_gfx_fmt},
        {"UnityEngine.RenderTexture::set_depthStencilFormat_Injected", rt_set_depth_fmt},
        {"UnityEngine.RenderTexture::SetMipMapCount_Injected", rt_set_mip_count},
        {"UnityEngine.RenderTexture::set_useMipMap_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_autoGenerateMips_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_antiAliasing_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_dimension_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_volumeDepth_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_enableRandomWrite_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_bindTextureMS_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_useDynamicScale_Injected", rt_noop},
        {"UnityEngine.RenderTexture::SetSRGBReadWrite_Injected", rt_noop},
        {"UnityEngine.RenderTexture::SetShadowSamplingMode_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_memorylessMode_Injected", rt_noop},
        {"UnityEngine.RenderTexture::set_vrUsage_Injected", rt_noop},
        {"UnityEngine.RenderTexture::Create_Injected", rt_true},
        {"UnityEngine.RenderTexture::Release_Injected", rt_noop},
        {"UnityEngine.RenderTexture::IsCreated_Injected", rt_true},
        {"UnityEngine.DebugLogHandler::Internal_Log_Injected", debug_internal_log},
        {"UnityEngine.Awaitable::WireupNextFrameAndEndOfFrameCallbacks", awaitable_wireup},
        {"UnityEngine.Application::get_platform", app_get_platform},
        {"UnityEngine.Application::get_isPlaying", app_get_is_playing},
        {"UnityEngine.Application::get_isEditor", app_get_is_editor},
        {"UnityEngine.Application::get_dataPath_Injected", app_get_data_path},
        {"UnityEngine.Application::get_streamingAssetsPath_Injected", app_get_streaming_path},
        {"UnityEngine.Application::get_persistentDataPath_Injected", app_get_persistent_path},
        {"UnityEngine.Application::get_temporaryCachePath_Injected", app_get_temp_path},
        {"UnityEngine.Bindings.BindingsAllocator::Free", bindings_free},
        {"UnityEngine.TextAsset::get_bytes_Injected", text_get_bytes},
        {"UnityEngine.TextAsset::GetDataPtr_Injected", text_data_ptr},
        {"UnityEngine.TextAsset::GetDataSize_Injected", text_data_size},
        {"UnityEngine.ResourcesAPIInternal::Load", resources_load},
        {"UnityEngine.JsonUtility::FromJsonInternal", json_from_internal},
        {"UnityEngine.ScriptableObject::CreateScriptableObjectInstanceFromType", so_create_from_type},
        {"UnityEngine.ScriptableObject::CreateScriptableObject", so_attach_native},
    };
    for (const auto& b : bindings) {
        if (host->vtable->register_icall(host, b.sig, b.fn, this) != UNITAS_SCRIPT_OK) {
            return Result<void>::fail(ErrorCode::ScriptError,
                                      std::string("Failed to register icall: ") + b.sig);
        }
    }
    return Result<void>::ok();
}

} // namespace unitas
