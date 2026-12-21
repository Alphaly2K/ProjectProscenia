#include "unitas/engine/unity_object_bridge.hpp"

#include "unitas/assets/object_decoders.hpp"
#include "unitas/core/log.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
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

void write_err(unitas_error_buf_t* out_err, const char* msg) noexcept {
    if (!out_err || !out_err->data || out_err->capacity == 0) return;
    std::snprintf(out_err->data, out_err->capacity, "%s", msg ? msg : "UnityObjectBridge error");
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
}

const NativeAssetObject* UnityObjectBridge::find_native(const void* cached_ptr) const noexcept {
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
    by_ptr_.clear();
    objects_.clear();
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

    if (core_module_ != UNITAS_VM_HANDLE_NULL && host->vtable->find_class) {
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "TextAsset",
                                       &cls_text_asset_);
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
        if (auto it = self->by_resource_key_.find(key); it != self->by_resource_key_.end()) {
            if (out_res && it->second->gc_handle != UNITAS_VM_HANDLE_NULL &&
                h->vtable->resolve_handle) {
                unitas_vm_object_t resolved = UNITAS_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, it->second->gc_handle, &resolved) ==
                    UNITAS_SCRIPT_OK) {
                    out_res->as.obj = resolved;
                    return UNITAS_SCRIPT_OK;
                }
            }
        }

        auto ref_r = self->assets_->load_resource(key);
        if (!ref_r) {
            log_message(LogLevel::Warning, "Resources.Load miss: " + key);
            return UNITAS_SCRIPT_OK;
        }
        const auto& ref = ref_r.value();
        if (ref.object->class_id == 49 && self->cls_text_asset_ != UNITAS_VM_HANDLE_NULL) {
            auto ta_r = decode_text_asset(ref.payload, ref.file->file.header.big_endian);
            if (!ta_r) {
                write_err(out_err, ta_r.error().message.c_str());
                return UNITAS_SCRIPT_ERR_INTERNAL;
            }
            unitas_vm_object_t vm_obj = UNITAS_VM_HANDLE_NULL;
            if (h->vtable->create_object(h, self->cls_text_asset_, &vm_obj, out_err) !=
                UNITAS_SCRIPT_OK) {
                return UNITAS_SCRIPT_ERR_INTERNAL;
            }
            auto nat = std::make_unique<NativeAssetObject>();
            nat->instance_id = self->next_instance_id_++;
            nat->class_id = ref.object->class_id;
            nat->name_utf8 = ta_r.value().name;
            nat->name_utf16 = utf8_to_utf16_basic(nat->name_utf8);
            nat->text_bytes = std::move(ta_r.value().script);
            if (h->vtable->set_field_ptr) {
                (void)h->vtable->set_field_ptr(h, vm_obj, "m_CachedPtr", nat.get());
            }
            if (h->vtable->retain_handle) {
                (void)h->vtable->retain_handle(h, vm_obj, 0, &nat->gc_handle);
            }
            const NativeAssetObject* raw_ptr = nat.get();
            self->by_ptr_.emplace(raw_ptr, raw_ptr);
            self->by_resource_key_.emplace(key, raw_ptr);
            self->objects_.push_back(std::move(nat));
            log_message(LogLevel::Info, "Resources.Load TextAsset ok: " + key + " (" +
                                            std::to_string(raw_ptr->text_bytes.size()) + " bytes)");
            if (out_res) {
                out_res->as.obj = vm_obj;
            }
            return UNITAS_SCRIPT_OK;
        }

        log_message(LogLevel::Warning, "Resources.Load unmaterialized class_id=" +
                                           std::to_string(ref.object->class_id) + " key=" + key);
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
        auto nat = std::make_unique<NativeAssetObject>();
        nat->instance_id = self->next_instance_id_++;
        nat->class_id = 114; // MonoBehaviour / ScriptableObject
        if (h->vtable->set_field_ptr) {
            (void)h->vtable->set_field_ptr(h, vm_obj, "m_CachedPtr", nat.get());
        }
        if (h->vtable->retain_handle) {
            (void)h->vtable->retain_handle(h, vm_obj, 0, &nat->gc_handle);
        }
        const NativeAssetObject* raw_ptr = nat.get();
        self->by_ptr_.emplace(raw_ptr, raw_ptr);
        self->objects_.push_back(std::move(nat));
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
        auto nat = std::make_unique<NativeAssetObject>();
        nat->instance_id = self->next_instance_id_++;
        nat->class_id = 114;
        if (h->vtable->set_field_ptr) {
            (void)h->vtable->set_field_ptr(h, argv[0].as.obj, "m_CachedPtr", nat.get());
        }
        if (h->vtable->retain_handle) {
            (void)h->vtable->retain_handle(h, argv[0].as.obj, 0, &nat->gc_handle);
        }
        const NativeAssetObject* raw_ptr = nat.get();
        self->by_ptr_.emplace(raw_ptr, raw_ptr);
        self->objects_.push_back(std::move(nat));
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

    auto app_get_is_editor = [](void*, unitas_script_host_t*, uint32_t, const unitas_value_t*,
                                unitas_value_t* out_res,
                                unitas_error_buf_t*) -> unitas_script_status_t {
        if (out_res) {
            out_res->kind = UNITAS_VAL_BOOL;
            out_res->as.b = 0;
        }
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
        {"UnityEngine.DebugLogHandler::Internal_Log_Injected", debug_internal_log},
        {"UnityEngine.Awaitable::WireupNextFrameAndEndOfFrameCallbacks", awaitable_wireup},
        {"UnityEngine.Application::get_platform", app_get_platform},
        {"UnityEngine.Application::get_isPlaying", app_get_is_playing},
        {"UnityEngine.Application::get_isEditor", app_get_is_editor},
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
