#include "leanclr_backend.h"
#include "game_quirks_pinvoke.hpp"
#include "gdiplus_shim.hpp"
#include "wire_dllhost_provider.hpp"
#if defined(PROSCENIA_HAS_PURISM)
#include "purism_pinvoke_bridge.h"
#endif

#include "alloc/general_allocation.h"
#include "bcl/mono/managed_layouts.h"
#include "host/services.h"
#include "public/leanclr.h"
#include "public/leanclr.hpp"
#include "utils/string_builder.h"
#include "vm/class.h"
#include "vm/customattribute.h"
#include "vm/field.h"
#include "vm/gchandle.h"
#include "vm/object.h"
#include "vm/rt_array.h"
#include "vm/rt_exception.h"
#include "vm/rt_string.h"
#include "vm/settings.h"
#include "metadata/aot_module.h"
#if !defined(_WIN32)
#include "metadata/module_def.h"
#include "vm/assembly.h"
#include "vm/marshal.h"
#include "vmutils/safehandle.h"
#include <cerrno>
#include <dlfcn.h>
#endif
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>
#if !defined(_WIN32)
#include <climits>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

struct RegisteredIcall {
    proscenia_script_host_t* host = nullptr;
    proscenia_icall_fn fn = nullptr;
    void* user_data = nullptr;
};

struct LeanClrImpl {
    bool initialized = false;
    uint64_t next_handle_id = 1;
    std::vector<std::string> search_dirs;
    std::unordered_map<std::string, std::vector<uint8_t>> memory_assemblies;
    std::unordered_map<std::string, std::unique_ptr<RegisteredIcall>> icalls;
    std::unordered_map<proscenia_vm_assembly_t, LeanclrAssembly*> assemblies;
    std::unordered_map<const LeanclrAssembly*, proscenia_vm_assembly_t> assembly_handles_by_ptr;
    std::unordered_map<proscenia_vm_class_t, LeanclrClass*> classes;
    std::unordered_map<proscenia_vm_method_t, const LeanclrMethodInfo*> methods;
    std::unordered_map<const LeanclrMethodInfo*, proscenia_vm_method_t> method_handles_by_ptr;
    std::unordered_map<proscenia_vm_object_t, void*> active_handles;
    std::unordered_map<const leanclr::metadata::RtClass*, proscenia_vm_class_t> class_handles_by_ptr;
    std::vector<const leanclr::metadata::RtFieldInfo*> field_defs;
    std::unordered_map<const leanclr::metadata::RtFieldInfo*, uint32_t> field_ids_by_ptr;
    const leanclr::metadata::RtClass* cls_unity_object = nullptr;
    const leanclr::metadata::RtClass* cls_serialize_field = nullptr;
    const leanclr::metadata::RtClass* cls_serialize_ref = nullptr;
    bool unity_meta_resolved = false;
    proscenia_script_stats_t stats{};
};

// LeanCLR's file loader and public invoker callbacks carry no host user_data pointer.
std::mutex g_loader_mutex;
LeanClrImpl* g_active_impl = nullptr;
std::atomic<proscenia_leanclr_log_fn> g_log_callback{nullptr};

void format_exception_err(proscenia_error_buf_t* out_err, const char* prefix, LeanclrException* ex) {
    if (!out_err || !out_err->data || out_err->capacity == 0) {
        return;
    }
    if (!ex) {
        std::snprintf(out_err->data, out_err->capacity, "%s", prefix ? prefix : "leanclr error");
        return;
    }
    leanclr::utils::Utf8StringBuilder sb;
    int depth = 0;
    for (auto* e = reinterpret_cast<leanclr::vm::RtException*>(ex); e && depth < 6;
         e = e->inner_exception, ++depth) {
        if (depth > 0) {
            sb.append_cstr(" ---> ");
        }
        leanclr::vm::Exception::format_exception(e, sb);
        if (e->stack_trace) {
            sb.append_cstr("\n");
            sb.append_utf16_str(leanclr::vm::String::get_chars_ptr(e->stack_trace),
                                static_cast<size_t>(leanclr::vm::String::get_length(e->stack_trace)));
        }
        if (e->trace_ips) {
            const int32_t fn = leanclr::vm::Array::get_array_length(e->trace_ips);
            for (int32_t fi = 0; fi < fn && fi < 16; ++fi) {
                auto* f = leanclr::vm::Array::get_array_data_at<leanclr::vm::RtStackFrame*>(
                    e->trace_ips, fi);
                if (f && f->method && f->method->method && f->method->method->parent) {
                    sb.append_cstr("\n  at ");
                    if (f->method->method->parent->namespaze &&
                        f->method->method->parent->namespaze[0] != '\0') {
                        sb.append_cstr(f->method->method->parent->namespaze);
                        sb.append_char('.');
                    }
                    sb.append_cstr(f->method->method->parent->name);
                    sb.append_cstr("::");
                    sb.append_cstr(f->method->method->name);
                }
            }
        }
        if (depth == 0) {
            static thread_local bool in_tostring = false;
            if (!in_tostring && e->klass) {
                in_tostring = true;
                LeanclrException* ex2 = nullptr;
                const auto* m_ts = leanclr_get_class_method_by_name(
                    reinterpret_cast<LeanclrClass*>(const_cast<leanclr::metadata::RtClass*>(e->klass)),
                    "ToString", &ex2);
                if (!m_ts) {
                    ex2 = nullptr;
                    auto* cur = e->klass->parent;
                    for (int d = 0; cur && d < 8 && !m_ts; ++d, cur = cur->parent) {
                        m_ts = leanclr_get_class_method_by_name(
                            reinterpret_cast<LeanclrClass*>(const_cast<leanclr::metadata::RtClass*>(cur)),
                            "ToString", &ex2);
                        if (ex2) { m_ts = nullptr; ex2 = nullptr; }
                    }
                }
                if (m_ts && !ex2) {
                    uint64_t arg_slot = reinterpret_cast<uintptr_t>(e);
                    uint64_t ret_slot = 0;
                    leanclr_invoke_with_buffer(
                        m_ts, reinterpret_cast<const LeanclrStackObject*>(&arg_slot),
                        reinterpret_cast<LeanclrStackObject*>(&ret_slot), &ex2);
                    auto* s = reinterpret_cast<leanclr::vm::RtString*>(ret_slot);
                    if (!ex2 && s) {
                        sb.append_cstr("\n[ToString] ");
                        sb.append_utf16_str(leanclr::vm::String::get_chars_ptr(s),
                                            static_cast<size_t>(leanclr::vm::String::get_length(s)));
                    }
                }
                in_tostring = false;
            }
        }
        if (e->trace_ips) {
            const int32_t n = leanclr::vm::Array::get_array_length(e->trace_ips);
            for (int32_t i = 0; i < n && i < 12; ++i) {
                auto* f = leanclr::vm::Array::get_array_data_at<leanclr::vm::RtStackFrame*>(
                    e->trace_ips, i);
                if (f && f->method && f->method->method && f->method->method->parent) {
                    sb.append_cstr("\n  at ");
                    if (f->method->method->parent->namespaze &&
                        f->method->method->parent->namespaze[0] != '\0') {
                        sb.append_cstr(f->method->method->parent->namespaze);
                        sb.append_char('.');
                    }
                    sb.append_cstr(f->method->method->parent->name);
                    sb.append_cstr("::");
                    sb.append_cstr(f->method->method->name);
                }
            }
        }
    }
    sb.sure_null_terminator_but_not_append();
    const char* detail = sb.get_const_chars();
    std::snprintf(out_err->data, out_err->capacity, "%s: %s",
                  prefix ? prefix : "managed exception", (detail && detail[0]) ? detail : "(empty)");
}

void leanclr_icall_trampoline(LeanclrMethodPointer /*method_ptr*/, const LeanclrMethodInfo* method,
                              const LeanclrStackObject* args, LeanclrStackObject* ret,
                              LeanclrException** exception) {
    const auto* rt_m = reinterpret_cast<const leanclr::metadata::RtMethodInfo*>(method);
    RegisteredIcall* binding = nullptr;
    if (rt_m && rt_m->parent && rt_m->parent->name && rt_m->name) {
        std::string key;
        if (rt_m->parent->namespaze && rt_m->parent->namespaze[0] != '\0') {
            key.append(rt_m->parent->namespaze);
            key.push_back('.');
        }
        key.append(rt_m->parent->name);
        key.append("::");
        key.append(rt_m->name);
        std::lock_guard<std::mutex> lock(g_loader_mutex);
        if (g_active_impl) {
            if (auto it = g_active_impl->icalls.find(key); it != g_active_impl->icalls.end()) {
                binding = it->second.get();
            }
        }
    }
    if (!binding || !binding->fn || !binding->host) {
        if (rt_m && rt_m->parent && rt_m->parent->name && rt_m->name) {
            std::string mkey;
            if (rt_m->parent->namespaze && rt_m->parent->namespaze[0] != '\0') {
                mkey.append(rt_m->parent->namespaze);
                mkey.push_back('.');
            }
            mkey.append(rt_m->parent->name);
            mkey.append("::");
            mkey.append(rt_m->name);
            if (auto cb = g_log_callback.load(std::memory_order_acquire)) {
                const std::string msg = "[MISSING_ICALL] " + mkey;
                cb(static_cast<int32_t>(leanclr::host::LogLevel::Warning), msg.c_str());
            }
        }
        if (exception) {
            *exception = reinterpret_cast<LeanclrException*>(
                leanclr::vm::Exception::raise_error_as_exception(
                    leanclr::RtErr::MissingMethod, nullptr, nullptr));
        }
        return;
    }

    auto* impl = static_cast<LeanClrImpl*>(binding->host->impl);
    if (impl) {
        ++impl->stats.icall_invokes;
        static const bool trace_icalls = (std::getenv("PROSCENIA_TRACE_ICALLS") != nullptr);
        if (trace_icalls && rt_m && rt_m->parent && rt_m->parent->name && rt_m->name) {
            std::fprintf(stderr, "[ICALL#%llu] %s%s%s::%s\n",
                         static_cast<unsigned long long>(impl->stats.icall_invokes),
                         (rt_m->parent->namespaze ? rt_m->parent->namespaze : ""),
                         (rt_m->parent->namespaze && rt_m->parent->namespaze[0] ? "." : ""),
                         rt_m->parent->name, rt_m->name);
        }
    }

    const bool is_static = rt_m && ((rt_m->flags & 0x0010u) != 0u);
    const uint32_t param_cnt = rt_m ? static_cast<uint32_t>(rt_m->parameter_count) : 0u;
    const uint32_t total_argc = param_cnt + (is_static ? 0u : 1u);
    std::vector<proscenia_value_t> argv(total_argc);
    std::deque<std::string> temp_strings;
    std::vector<std::vector<uint8_t>> temp_structs;

    size_t offset = 0;
    uint32_t out_idx = 0;
    if (!is_static && args) {
        void* self_ptr = nullptr;
        leanclr_get_argument(args, &offset, &self_ptr, sizeof(self_ptr));
        argv[out_idx].kind = PROSCENIA_VAL_OBJECT;
        argv[out_idx].as.obj = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(self_ptr));
        ++out_idx;
    }

    for (uint32_t i = 0; i < param_cnt && args; ++i) {
        const auto* param_sig = (rt_m && rt_m->parameters) ? rt_m->parameters[i] : nullptr;
        auto& dst = argv[out_idx++];
        if (param_sig && param_sig->is_by_ref()) {
            void* p = nullptr;
            leanclr_get_argument(args, &offset, &p, sizeof(p));
            dst.kind = PROSCENIA_VAL_PTR;
            dst.as.ptr = p;
            continue;
        }
        const auto ele = param_sig ? param_sig->ele_type : leanclr::metadata::RtElementType::U8;
        switch (ele) {
            case leanclr::metadata::RtElementType::Boolean: {
                int32_t v = 0;
                leanclr_get_argument(args, &offset, &v, sizeof(v));
                dst.kind = PROSCENIA_VAL_BOOL;
                dst.as.b = v ? 1 : 0;
                break;
            }
            case leanclr::metadata::RtElementType::I1:
            case leanclr::metadata::RtElementType::I2:
            case leanclr::metadata::RtElementType::I4: {
                int32_t v = 0;
                leanclr_get_argument(args, &offset, &v, sizeof(v));
                dst.kind = PROSCENIA_VAL_I32;
                dst.as.i32 = v;
                break;
            }
            case leanclr::metadata::RtElementType::U1:
            case leanclr::metadata::RtElementType::U2:
            case leanclr::metadata::RtElementType::Char:
            case leanclr::metadata::RtElementType::U4: {
                uint32_t v = 0;
                leanclr_get_argument(args, &offset, &v, sizeof(v));
                dst.kind = PROSCENIA_VAL_U32;
                dst.as.u32 = v;
                break;
            }
            case leanclr::metadata::RtElementType::I8: {
                int64_t v = 0;
                leanclr_get_argument(args, &offset, &v, sizeof(v));
                dst.kind = PROSCENIA_VAL_I64;
                dst.as.i64 = v;
                break;
            }
            case leanclr::metadata::RtElementType::U8: {
                uint64_t v = 0;
                leanclr_get_argument(args, &offset, &v, sizeof(v));
                dst.kind = PROSCENIA_VAL_U64;
                dst.as.u64 = v;
                break;
            }
            case leanclr::metadata::RtElementType::R4: {
                float v = 0.0f;
                leanclr_get_argument(args, &offset, &v, sizeof(v));
                dst.kind = PROSCENIA_VAL_F32;
                dst.as.f32 = v;
                break;
            }
            case leanclr::metadata::RtElementType::R8: {
                double v = 0.0;
                leanclr_get_argument(args, &offset, &v, sizeof(v));
                dst.kind = PROSCENIA_VAL_F64;
                dst.as.f64 = v;
                break;
            }
            case leanclr::metadata::RtElementType::String: {
                void* p = nullptr;
                leanclr_get_argument(args, &offset, &p, sizeof(p));
                dst.kind = PROSCENIA_VAL_UTF8_VIEW;
                if (p) {
                    auto* s = static_cast<leanclr::vm::RtString*>(p);
                    leanclr::utils::Utf8StringBuilder sb;
                    sb.append_utf16_str(&s->first_char, static_cast<size_t>(s->length));
                    sb.sure_null_terminator_but_not_append();
                    temp_strings.emplace_back(sb.get_const_chars(), sb.length());
                    dst.as.utf8 = {temp_strings.back().data(), temp_strings.back().size()};
                } else {
                    dst.as.utf8 = {nullptr, 0u};
                }
                break;
            }
            case leanclr::metadata::RtElementType::Ptr:
            case leanclr::metadata::RtElementType::ByRef:
            case leanclr::metadata::RtElementType::I:
            case leanclr::metadata::RtElementType::U: {
                void* p = nullptr;
                leanclr_get_argument(args, &offset, &p, sizeof(p));
                dst.kind = PROSCENIA_VAL_PTR;
                dst.as.ptr = p;
                break;
            }
            case leanclr::metadata::RtElementType::ValueType: {
                auto vcls_r = leanclr::vm::Class::get_class_from_typesig(param_sig);
                if (vcls_r.is_ok()) {
                    auto* vk = vcls_r.unwrap();
                    if (vk && vk->namespaze && vk->name &&
                        std::strcmp(vk->namespaze, "UnityEngine") == 0) {
                        if (std::strcmp(vk->name, "Vector3") == 0) {
                            float v[3] = {};
                            leanclr_get_argument(args, &offset, v, sizeof(v));
                            dst.kind = PROSCENIA_VAL_VEC3;
                            dst.as.v3 = {v[0], v[1], v[2]};
                            break;
                        }
                        if (std::strcmp(vk->name, "Vector2") == 0) {
                            float v[2] = {};
                            leanclr_get_argument(args, &offset, v, sizeof(v));
                            dst.kind = PROSCENIA_VAL_VEC2;
                            dst.as.v2 = {v[0], v[1]};
                            break;
                        }
                        if (std::strcmp(vk->name, "Vector4") == 0 ||
                            std::strcmp(vk->name, "Color") == 0 ||
                            std::strcmp(vk->name, "Rect") == 0) {
                            float v[4] = {};
                            leanclr_get_argument(args, &offset, v, sizeof(v));
                            dst.kind = PROSCENIA_VAL_VEC4;
                            dst.as.v4 = {v[0], v[1], v[2], v[3]};
                            break;
                        }
                        if (std::strcmp(vk->name, "Quaternion") == 0) {
                            float v[4] = {};
                            leanclr_get_argument(args, &offset, v, sizeof(v));
                            dst.kind = PROSCENIA_VAL_QUAT;
                            dst.as.v4 = {v[0], v[1], v[2], v[3]};
                            break;
                        }
                    }
                    if (vk) {
                        const bool fields_ready =
                            leanclr::vm::Class::has_initialized_part(
                                vk, leanclr::metadata::RtClassInitPart::Field) ||
                            (leanclr::vm::Class::initialize_super_types(vk).is_ok() &&
                             leanclr::vm::Class::initialize_fields(vk).is_ok());
                        const uint32_t sz =
                            fields_ready
                                ? leanclr::vm::Class::get_instance_size_without_object_header(vk)
                                : 0u;
                        if (sz == 4u) {
                            int32_t v = 0;
                            leanclr_get_argument(args, &offset, &v, sizeof(v));
                            dst.kind = PROSCENIA_VAL_I32;
                            dst.as.i32 = v;
                            break;
                        }
                        if (sz > 0u && sz <= 256u) {
                            // Keep the copied value-type payload alive for the icall duration.
                            // Inner vector heap storage stays at a stable address across pushes.
                            temp_structs.emplace_back(sz, 0u);
                            leanclr_get_argument(args, &offset, temp_structs.back().data(), sz);
                            dst.kind = PROSCENIA_VAL_PTR;
                            dst.as.ptr = temp_structs.back().data();
                            break;
                        }
                    }
                }
                void* p = nullptr;
                leanclr_get_argument(args, &offset, &p, sizeof(p));
                dst.kind = PROSCENIA_VAL_OBJECT;
                dst.as.obj = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(p));
                break;
            }
            default: {
                void* p = nullptr;
                leanclr_get_argument(args, &offset, &p, sizeof(p));
                dst.kind = PROSCENIA_VAL_OBJECT;
                dst.as.obj = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(p));
                break;
            }
        }
    }

    proscenia_value_t result{};
    result.kind = PROSCENIA_VAL_VOID;
    char err_buf[256] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    const proscenia_script_status_t st =
        binding->fn(binding->user_data, binding->host, out_idx, argv.data(), &result, &err);
    if (st != PROSCENIA_SCRIPT_OK) {
        if (exception) {
            leanclr::vm::Exception::raise_internal_runtime_error_as_exception(
                leanclr::RtErr::NotSupported, err_buf[0] ? err_buf : "icall failed");
            *exception = reinterpret_cast<LeanclrException*>(
                leanclr::vm::Exception::get_and_clear_current_exception());
        }
        return;
    }

    if (ret) {
        switch (result.kind) {
            case PROSCENIA_VAL_VOID:
                if (rt_m && rt_m->ret_stack_object_size > 0) {
                    std::memset(ret, 0,
                                static_cast<size_t>(rt_m->ret_stack_object_size) *
                                    LEANCLR_STACK_OBJECT_SIZE);
                }
                break;
            case PROSCENIA_VAL_BOOL: leanclr_set_return_value(ret, &result.as.b, sizeof(int32_t)); break;
            case PROSCENIA_VAL_I32: leanclr_set_return_value(ret, &result.as.i32, sizeof(int32_t)); break;
            case PROSCENIA_VAL_U32: leanclr_set_return_value(ret, &result.as.u32, sizeof(uint32_t)); break;
            case PROSCENIA_VAL_I64: leanclr_set_return_value(ret, &result.as.i64, sizeof(int64_t)); break;
            case PROSCENIA_VAL_U64: leanclr_set_return_value(ret, &result.as.u64, sizeof(uint64_t)); break;
            case PROSCENIA_VAL_F32: leanclr_set_return_value(ret, &result.as.f32, sizeof(float)); break;
            case PROSCENIA_VAL_F64: leanclr_set_return_value(ret, &result.as.f64, sizeof(double)); break;
            case PROSCENIA_VAL_PTR: leanclr_set_return_value(ret, &result.as.ptr, sizeof(void*)); break;
            case PROSCENIA_VAL_OBJECT: {
                void* p = reinterpret_cast<void*>(static_cast<uintptr_t>(result.as.obj));
                leanclr_set_return_value(ret, &p, sizeof(void*));
                break;
            }
            case PROSCENIA_VAL_UTF8_VIEW: {
                auto* s = result.as.utf8.data
                              ? leanclr::vm::String::create_string_from_utf8chars(
                                    result.as.utf8.data,
                                    static_cast<int32_t>(result.as.utf8.length))
                              : nullptr;
                void* p = s;
                leanclr_set_return_value(ret, &p, sizeof(void*));
                break;
            }
            case PROSCENIA_VAL_VEC2:
                if (!rt_m || sizeof(result.as.v2) <=
                                 static_cast<size_t>(rt_m->ret_stack_object_size) *
                                     LEANCLR_STACK_OBJECT_SIZE) {
                    leanclr_set_return_value(ret, &result.as.v2, sizeof(result.as.v2));
                }
                break;
            case PROSCENIA_VAL_VEC3:
                if (!rt_m || sizeof(result.as.v3) <=
                                 static_cast<size_t>(rt_m->ret_stack_object_size) *
                                     LEANCLR_STACK_OBJECT_SIZE) {
                    leanclr_set_return_value(ret, &result.as.v3, sizeof(result.as.v3));
                }
                break;
            case PROSCENIA_VAL_VEC4:
            case PROSCENIA_VAL_QUAT:
                if (!rt_m || sizeof(result.as.v4) <=
                                 static_cast<size_t>(rt_m->ret_stack_object_size) *
                                     LEANCLR_STACK_OBJECT_SIZE) {
                    leanclr_set_return_value(ret, &result.as.v4, sizeof(result.as.v4));
                }
                break;
            case PROSCENIA_VAL_BYTES:
                if (result.as.bytes.size > 0u &&
                    result.as.bytes.size <= sizeof(result.as.bytes.data) &&
                    (!rt_m || result.as.bytes.size <=
                                  static_cast<size_t>(rt_m->ret_stack_object_size) *
                                      LEANCLR_STACK_OBJECT_SIZE)) {
                    leanclr_set_return_value(ret, result.as.bytes.data, result.as.bytes.size);
                }
                break;
            default: break;
        }
    }
}

void set_err(proscenia_error_buf_t* out_err, const char* msg) noexcept {
    if (!out_err || !out_err->data || out_err->capacity == 0) {
        return;
    }
    std::snprintf(out_err->data, out_err->capacity, "%s", msg ? msg : "leanclr backend error");
}

LeanClrImpl* get_impl(proscenia_script_host_t* host) noexcept {
    return host ? static_cast<LeanClrImpl*>(host->impl) : nullptr;
}

std::string strip_dll_ext(const std::string& name) {
    if (name.size() > 4u) {
        const std::string tail = name.substr(name.size() - 4u);
        if (tail == ".dll" || tail == ".DLL" || tail == ".exe" || tail == ".EXE") {
            return name.substr(0u, name.size() - 4u);
        }
    }
    return name;
}

bool read_into_leanclr_buf(const std::string& path, leanclr::host::FileData& out_data) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return false;
    }
    const auto sz = ifs.tellg();
    if (sz <= 0) {
        return false;
    }
    auto* buf = static_cast<uint8_t*>(
        leanclr::alloc::GeneralAllocation::malloc(static_cast<size_t>(sz)));
    if (!buf) {
        return false;
    }
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(buf), sz)) {
        leanclr::alloc::GeneralAllocation::free(buf);
        return false;
    }
    out_data.data = buf;
    out_data.length = static_cast<size_t>(sz);
    out_data.shared = false;
    return true;
}

bool leanclr_file_loader(const char* assembly_name, const char* extension,
                         leanclr::host::FileData& file_data) {
    if (!assembly_name || !extension) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_loader_mutex);
    if (!g_active_impl) {
        return false;
    }

    const std::string key = assembly_name;
    if (auto it = g_active_impl->memory_assemblies.find(key);
        it != g_active_impl->memory_assemblies.end() && !it->second.empty()) {
        auto* buf = static_cast<uint8_t*>(
            leanclr::alloc::GeneralAllocation::malloc(it->second.size()));
        if (!buf) return false;
        std::memcpy(buf, it->second.data(), it->second.size());
        file_data.data = buf;
        file_data.length = it->second.size();
        file_data.shared = false;
        return true;
    }

    const std::string filename = std::string(assembly_name) + "." + extension;
    for (const auto& dir : g_active_impl->search_dirs) {
        const std::string direct = dir + "/" + filename;
        if (read_into_leanclr_buf(direct, file_data)) {
            return true;
        }
        const std::string facade = dir + "/Facades/" + filename;
        if (read_into_leanclr_buf(facade, file_data)) {
            return true;
        }
    }
    return false;
}

void lc_destroy(proscenia_script_host_t* host) {
    if (!host) return;
    auto* impl = get_impl(host);
    {
        std::lock_guard<std::mutex> lock(g_loader_mutex);
        if (g_active_impl == impl) {
            g_active_impl = nullptr;
        }
    }
    delete impl;
    delete host;
}

#if !defined(_WIN32)
void posix_kernel32_set_thread_error_mode(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                          const LeanclrStackObject* args, LeanclrStackObject* ret,
                                          LeanclrException**) {
    if (args) {
        size_t off = 0;
        uint32_t mode = 0;
        uint32_t* old_mode = nullptr;
        leanclr_get_argument(args, &off, &mode, sizeof(mode));
        leanclr_get_argument(args, &off, &old_mode, sizeof(old_mode));
        if (old_mode) {
            *old_mode = 0u;
        }
    }
    if (ret) {
        int32_t ok = 1;
        leanclr_set_return_value(ret, &ok, sizeof(ok));
    }
}

void posix_kernel32_get_file_attributes_ex(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                           const LeanclrStackObject* args, LeanclrStackObject* ret,
                                           LeanclrException**) {
    int32_t ok = 0;
    if (args) {
        size_t off = 0;
        void* name_ptr = nullptr;
        uint32_t info_level = 0;
        uint8_t* file_info = nullptr;
        leanclr_get_argument(args, &off, &name_ptr, sizeof(name_ptr));
        leanclr_get_argument(args, &off, &info_level, sizeof(info_level));
        leanclr_get_argument(args, &off, &file_info, sizeof(file_info));
        if (name_ptr && file_info) {
            auto* s = static_cast<leanclr::vm::RtString*>(name_ptr);
            leanclr::utils::Utf8StringBuilder sb;
            sb.append_utf16_str(&s->first_char, static_cast<size_t>(s->length));
            sb.sure_null_terminator_but_not_append();
            std::string path(sb.get_const_chars(), sb.length());
            for (char& ch : path) {
                if (ch == '\\') ch = '/';
            }
            std::memset(file_info, 0, 36u); // sizeof(WIN32_FILE_ATTRIBUTE_DATA)
            struct stat st{};
            int stat_rc = ::stat(path.c_str(), &st);
            if (stat_rc != 0 && errno == ENOENT) {
                // Windows-targeted Unity games (e.g. Utage) strip "file:///" (8 chars)
                // from "file:///abs/path" before File.Exists; Windows BCL then expands
                // the resulting relative path against cwd (<cwd>/abs/path). Retry as
                // an absolute POSIX path when cwd is non-root.
                char cwd_buf[PATH_MAX] = {};
                if (::getcwd(cwd_buf, sizeof(cwd_buf)) != nullptr) {
                    std::string cwd(cwd_buf);
                    while (cwd.size() > 1u && cwd.back() == '/') {
                        cwd.pop_back();
                    }
                    if (cwd.size() > 1u && path.size() > cwd.size() + 1u &&
                        path.compare(0, cwd.size(), cwd) == 0 && path[cwd.size()] == '/') {
                        const std::string abs_path = path.substr(cwd.size());
                        if (::stat(abs_path.c_str(), &st) == 0) {
                            path = abs_path;
                            stat_rc = 0;
                        }
                    }
                }
            }
            if (stat_rc == 0) {
                const uint32_t attrs = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
                const uint64_t fsz = static_cast<uint64_t>(st.st_size);
                const uint32_t hi = static_cast<uint32_t>(fsz >> 32u);
                const uint32_t lo = static_cast<uint32_t>(fsz & 0xFFFFFFFFu);
                std::memcpy(file_info + 0u, &attrs, sizeof(attrs));
                std::memcpy(file_info + 28u, &hi, sizeof(hi));
                std::memcpy(file_info + 32u, &lo, sizeof(lo));
                leanclr::vm::Marshal::set_last_win32_error(0);
                ok = 1;
            } else {
                const int32_t werr = (errno == ENOENT) ? 2 : (errno == ENOTDIR) ? 3 : 5;
                leanclr::vm::Marshal::set_last_win32_error(werr);
            }
            if (std::getenv("PROSCENIA_TRACE_ICALLS") != nullptr) {
                std::fprintf(stderr, "[K32] GetFileAttributesEx('%s') -> ok=%d errno=%d\n",
                             path.c_str(), ok, ok ? 0 : errno);
            }
        }
    }
    if (ret) {
        leanclr_set_return_value(ret, &ok, sizeof(ok));
    }
}

void posix_kernel32_find_first_file_ex(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                       const LeanclrStackObject*, LeanclrStackObject* ret,
                                       LeanclrException**) {
    // Return an invalid SafeFindHandle (-1) so DirectoryExists / FileExists treat missing paths
    // as not found instead of throwing NotSupportedException.
    leanclr::vm::RtObject* safe_handle = nullptr;
    auto* corlib = leanclr::vm::Assembly::get_corlib();
    if (corlib && corlib->mod) {
        auto cls_r = corlib->mod->get_class_by_name(
            "Microsoft.Win32.SafeHandles.SafeFindHandle", false, true);
        if (cls_r.is_ok() && cls_r.unwrap()) {
            auto sh_r = leanclr::vmutils::SafeHandle::new_safe_handle(cls_r.unwrap(), -1);
            if (sh_r.is_ok()) {
                safe_handle = sh_r.unwrap();
            }
        }
    }
    leanclr::vm::Marshal::set_last_win32_error(2); // ERROR_FILE_NOT_FOUND
    if (ret) {
        void* p = safe_handle;
        leanclr_set_return_value(ret, &p, sizeof(p));
    }
}

void posix_kernel32_noop_true(LeanclrMethodPointer, const LeanclrMethodInfo*,
                              const LeanclrStackObject*, LeanclrStackObject* ret,
                              LeanclrException**) {
    if (ret) {
        int32_t ok = 1;
        leanclr_set_return_value(ret, &ok, sizeof(ok));
    }
}

void posix_kernel32_create_file(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                const LeanclrStackObject* args, LeanclrStackObject* ret,
                                LeanclrException**) {
    // Directory enumeration on Mono 4.5 Windows BCL calls CreateFilePrivate with
    // FILE_FLAG_BACKUP_SEMANTICS (0x02000000) followed by NtQueryDirectoryFile.
    // Returning a valid sentinel handle for directories lets NtQueryDirectoryFile report
    // STATUS_NO_MORE_FILES cleanly without failing on missing Windows FormatMessage.
    intptr_t handle = -1;
    if (args) {
        size_t off = 0;
        void* name_ptr = nullptr;
        int32_t access = 0, share = 0, mode = 0, flags = 0;
        void* sec_attr = nullptr;
        leanclr_get_argument(args, &off, &name_ptr, sizeof(name_ptr));
        leanclr_get_argument(args, &off, &access, sizeof(access));
        leanclr_get_argument(args, &off, &share, sizeof(share));
        leanclr_get_argument(args, &off, &sec_attr, sizeof(sec_attr));
        leanclr_get_argument(args, &off, &mode, sizeof(mode));
        leanclr_get_argument(args, &off, &flags, sizeof(flags));
        (void)name_ptr;
        (void)access;
        (void)share;
        (void)sec_attr;
        (void)mode;
        if ((flags & 0x02000000) != 0) {
            handle = 1;
        }
        if (std::getenv("PROSCENIA_TRACE_ICALLS") != nullptr) {
            std::fprintf(stderr, "[K32] CreateFilePrivate(flags=0x%x mode=%d) -> %lld\n", flags,
                         mode, static_cast<long long>(handle));
        }
    }
    if (ret) {
        leanclr_set_return_value(ret, &handle, sizeof(handle));
    }
}

void posix_kernel32_get_tz_info(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                const LeanclrStackObject* args, LeanclrStackObject* ret,
                                LeanclrException**) {
    if (args) {
        size_t off = 0;
        void* tz_ptr = nullptr;
        leanclr_get_argument(args, &off, &tz_ptr, sizeof(tz_ptr));
        if (tz_ptr) {
            // sizeof(TIME_ZONE_INFORMATION) == 172 bytes (zeroed = UTC, no DST).
            std::memset(tz_ptr, 0, 172u);
        }
    }
    if (ret) {
        uint32_t tz_id = 0; // TIME_ZONE_ID_UNKNOWN
        leanclr_set_return_value(ret, &tz_id, sizeof(tz_id));
    }
}

void posix_kernel32_get_dynamic_tz_info(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                        const LeanclrStackObject* args, LeanclrStackObject* ret,
                                        LeanclrException**) {
    if (args) {
        size_t off = 0;
        void* tz_ptr = nullptr;
        leanclr_get_argument(args, &off, &tz_ptr, sizeof(tz_ptr));
        if (tz_ptr) {
            // sizeof(TIME_DYNAMIC_ZONE_INFORMATION) == 432 bytes (zeroed = UTC, no DST).
            std::memset(tz_ptr, 0, 432u);
        }
    }
    if (ret) {
        uint32_t tz_id = 0; // TIME_ZONE_ID_UNKNOWN
        leanclr_set_return_value(ret, &tz_id, sizeof(tz_id));
    }
}

void posix_advapi32_reg_not_found(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                  const LeanclrStackObject*, LeanclrStackObject* ret,
                                  LeanclrException**) {
    if (ret) {
        int32_t rc = 2; // ERROR_FILE_NOT_FOUND (no Windows registry on POSIX)
        leanclr_set_return_value(ret, &rc, sizeof(rc));
    }
}

void posix_advapi32_reg_no_more_items(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                      const LeanclrStackObject*, LeanclrStackObject* ret,
                                      LeanclrException**) {
    if (ret) {
        int32_t rc = 259; // ERROR_NO_MORE_ITEMS
        leanclr_set_return_value(ret, &rc, sizeof(rc));
    }
}

void posix_advapi32_reg_ok(LeanclrMethodPointer, const LeanclrMethodInfo*,
                           const LeanclrStackObject*, LeanclrStackObject* ret,
                           LeanclrException**) {
    if (ret) {
        int32_t rc = 0; // ERROR_SUCCESS
        leanclr_set_return_value(ret, &rc, sizeof(rc));
    }
}

void posix_ntdll_no_more_files(LeanclrMethodPointer, const LeanclrMethodInfo*,
                               const LeanclrStackObject*, LeanclrStackObject* ret,
                               LeanclrException**) {
    if (std::getenv("PROSCENIA_TRACE_ICALLS") != nullptr) {
        std::fprintf(stderr, "[NTDLL] NtQueryDirectoryFile -> STATUS_NO_MORE_FILES\n");
    }
    if (ret) {
        int32_t status = static_cast<int32_t>(0x80000006u); // STATUS_NO_MORE_FILES
        leanclr_set_return_value(ret, &status, sizeof(status));
    }
}

std::string posix_k32_string_to_path(void* name_ptr) {
    if (!name_ptr) return {};
    auto* s = static_cast<leanclr::vm::RtString*>(name_ptr);
    leanclr::utils::Utf8StringBuilder sb;
    sb.append_utf16_str(&s->first_char, static_cast<size_t>(s->length));
    sb.sure_null_terminator_but_not_append();
    std::string path(sb.get_const_chars(), sb.length());
    for (char& ch : path) {
        if (ch == '\\') ch = '/';
    }
    if (path.rfind("//?/", 0) == 0) {
        path.erase(0, 4);
    }
    return path;
}

int32_t posix_k32_ec_to_win32(const std::error_code& ec) noexcept {
    if (!ec) return 0;
    const int v = ec.value();
    if (v == ENOENT) return 2;   // ERROR_FILE_NOT_FOUND
    if (v == ENOTDIR) return 3;  // ERROR_PATH_NOT_FOUND
    if (v == EEXIST) return 80;  // ERROR_FILE_EXISTS
    if (v == EACCES || v == EPERM) return 5; // ERROR_ACCESS_DENIED
    return 5;
}

void posix_kernel32_copy_file_ex(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                 const LeanclrStackObject* args, LeanclrStackObject* ret,
                                 LeanclrException**) {
    int32_t ok = 0;
    if (args) {
        size_t off = 0;
        void* src_ptr = nullptr;
        void* dst_ptr = nullptr;
        void* prog_fn = nullptr;
        void* prog_data = nullptr;
        void* cancel_ptr = nullptr;
        int32_t copy_flags = 0;
        leanclr_get_argument(args, &off, &src_ptr, sizeof(src_ptr));
        leanclr_get_argument(args, &off, &dst_ptr, sizeof(dst_ptr));
        leanclr_get_argument(args, &off, &prog_fn, sizeof(prog_fn));
        leanclr_get_argument(args, &off, &prog_data, sizeof(prog_data));
        leanclr_get_argument(args, &off, &cancel_ptr, sizeof(cancel_ptr));
        leanclr_get_argument(args, &off, &copy_flags, sizeof(copy_flags));
        const std::string src = posix_k32_string_to_path(src_ptr);
        const std::string dst = posix_k32_string_to_path(dst_ptr);
        if (!src.empty() && !dst.empty()) {
            const bool fail_if_exists = (copy_flags & 0x1) != 0; // COPY_FILE_FAIL_IF_EXISTS
            std::error_code ec;
            if (!fail_if_exists) {
                (void)fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
            } else if (fs::exists(dst, ec)) {
                ec = std::make_error_code(std::errc::file_exists);
            } else {
                ec.clear();
                (void)fs::copy_file(src, dst, fs::copy_options::none, ec);
            }
            if (!ec) {
                leanclr::vm::Marshal::set_last_win32_error(0);
                ok = 1;
            } else {
                leanclr::vm::Marshal::set_last_win32_error(posix_k32_ec_to_win32(ec));
            }
        }
    }
    if (ret) {
        leanclr_set_return_value(ret, &ok, sizeof(ok));
    }
}

void posix_kernel32_delete_file(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                const LeanclrStackObject* args, LeanclrStackObject* ret,
                                LeanclrException**) {
    int32_t ok = 0;
    if (args) {
        size_t off = 0;
        void* path_ptr = nullptr;
        leanclr_get_argument(args, &off, &path_ptr, sizeof(path_ptr));
        const std::string path = posix_k32_string_to_path(path_ptr);
        if (!path.empty()) {
            std::error_code ec;
            const bool removed = fs::remove(path, ec);
            if (!ec && removed) {
                leanclr::vm::Marshal::set_last_win32_error(0);
                ok = 1;
            } else if (!ec && !removed) {
                leanclr::vm::Marshal::set_last_win32_error(2); // ERROR_FILE_NOT_FOUND
            } else {
                leanclr::vm::Marshal::set_last_win32_error(posix_k32_ec_to_win32(ec));
            }
        }
    }
    if (ret) {
        leanclr_set_return_value(ret, &ok, sizeof(ok));
    }
}

void posix_kernel32_move_file_ex(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                 const LeanclrStackObject* args, LeanclrStackObject* ret,
                                 LeanclrException**) {
    int32_t ok = 0;
    if (args) {
        size_t off = 0;
        void* src_ptr = nullptr;
        void* dst_ptr = nullptr;
        uint32_t flags = 0;
        leanclr_get_argument(args, &off, &src_ptr, sizeof(src_ptr));
        leanclr_get_argument(args, &off, &dst_ptr, sizeof(dst_ptr));
        leanclr_get_argument(args, &off, &flags, sizeof(flags));
        const std::string src = posix_k32_string_to_path(src_ptr);
        const std::string dst = posix_k32_string_to_path(dst_ptr);
        if (!src.empty() && !dst.empty()) {
            const bool replace_existing = (flags & 0x1u) != 0u; // MOVEFILE_REPLACE_EXISTING
            std::error_code ec;
            if (!replace_existing && fs::exists(dst, ec)) {
                leanclr::vm::Marshal::set_last_win32_error(183); // ERROR_ALREADY_EXISTS
            } else {
                ec.clear();
                fs::rename(src, dst, ec);
                if (!ec) {
                    leanclr::vm::Marshal::set_last_win32_error(0);
                    ok = 1;
                } else {
                    leanclr::vm::Marshal::set_last_win32_error(posix_k32_ec_to_win32(ec));
                }
            }
        }
    }
    if (ret) {
        leanclr_set_return_value(ret, &ok, sizeof(ok));
    }
}

void posix_kernel32_create_directory(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                     const LeanclrStackObject* args, LeanclrStackObject* ret,
                                     LeanclrException**) {
    int32_t ok = 0;
    if (args) {
        size_t off = 0;
        void* name_ptr = nullptr;
        leanclr_get_argument(args, &off, &name_ptr, sizeof(name_ptr));
        if (name_ptr) {
            auto* s = static_cast<leanclr::vm::RtString*>(name_ptr);
            leanclr::utils::Utf8StringBuilder sb;
            sb.append_utf16_str(&s->first_char, static_cast<size_t>(s->length));
            sb.sure_null_terminator_but_not_append();
            std::string path(sb.get_const_chars(), sb.length());
            for (char& ch : path) {
                if (ch == '\\') ch = '/';
            }
            if (path.rfind("//?/", 0) == 0) {
                path.erase(0, 4);
            }
            std::error_code ec;
            const bool exists = fs::is_directory(path, ec);
            if (exists) {
                leanclr::vm::Marshal::set_last_win32_error(183); // ERROR_ALREADY_EXISTS
                ok = 0;
            } else {
                ec.clear();
                const bool created = fs::create_directories(path, ec);
                if (!ec && (created || fs::is_directory(path, ec))) {
                    leanclr::vm::Marshal::set_last_win32_error(0);
                    ok = 1;
                } else {
                    leanclr::vm::Marshal::set_last_win32_error(3); // ERROR_PATH_NOT_FOUND
                    ok = 0;
                }
            }
            if (std::getenv("PROSCENIA_TRACE_ICALLS") != nullptr) {
                std::fprintf(stderr, "[K32] CreateDirectory('%s') -> ok=%d ec=%d\n", path.c_str(),
                             ok, ec.value());
            }
        }
    }
    if (ret) {
        leanclr_set_return_value(ret, &ok, sizeof(ok));
    }
}

static proscenia_image_decode_fn g_host_image_decoder = nullptr;
static proscenia_opus_decoder_ops_t g_host_opus_ops{};
static proscenia_steamworks_provider_t g_steam_provider{};
static std::mutex g_leanaot_mutex;
static std::string g_leanaot_dylib_path;
static void* g_leanaot_handle = nullptr;
static bool g_leanaot_loaded = false;

static bool leanaot_platform_allows_dlopen() {
#if defined(_WIN32) || defined(__EMSCRIPTEN__)
    return false;
#elif defined(__APPLE__) && TARGET_OS_IPHONE
    return false;
#else
    return true;
#endif
}

static void try_load_leanaot_before_init(const proscenia_script_host_config_t* config) {
#if defined(_WIN32)
    (void)config;
#else
    std::lock_guard<std::mutex> lock(g_leanaot_mutex);
    if (g_leanaot_loaded) {
        return;
    }
    std::string candidate = g_leanaot_dylib_path;
    if (candidate.empty()) {
        if (const char* env_path = std::getenv("PROSCENIA_LEANAOT_LIB"); env_path && env_path[0]) {
            candidate = env_path;
        }
    }
    if (candidate.empty() && config && config->managed_dir_utf8 && config->managed_dir_utf8[0]) {
#if defined(__APPLE__)
        const char* kDefaultName = "proscenia_leanaot.dylib";
#else
        const char* kDefaultName = "proscenia_leanaot.so";
#endif
        fs::path auto_path = fs::path(config->managed_dir_utf8) / kDefaultName;
        std::error_code ec;
        if (fs::is_regular_file(auto_path, ec)) {
            candidate = auto_path.string();
        }
    }
    if (candidate.empty()) {
        return;
    }
    if (!config || config->forbid_jit != 0u || !leanaot_platform_allows_dlopen()) {
        std::fprintf(stderr, "[LeanCLR] LeanAOT module skipped (forbid_jit=%u): %s\n",
                     config ? config->forbid_jit : 1u, candidate.c_str());
        return;
    }
    void* handle = ::dlopen(candidate.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        std::fprintf(stderr, "[LeanCLR] warning: LeanAOT dlopen('%s') failed: %s\n",
                     candidate.c_str(), ::dlerror());
        return;
    }
    using GetModulesFn = const leanclr::metadata::RtAotModulesData* (*)(void);
    const leanclr::metadata::RtAotModulesData* data = nullptr;
    if (auto fn = reinterpret_cast<GetModulesFn>(
            ::dlsym(handle, "proscenia_leanaot_get_modules_data"))) {
        data = fn();
    } else if (auto sym = reinterpret_cast<const leanclr::metadata::RtAotModulesData*>(
                   ::dlsym(handle, "g_aot_modules_data"))) {
        data = sym;
    }
    if (!data) {
        std::fprintf(stderr,
                     "[LeanCLR] warning: LeanAOT '%s' missing proscenia_leanaot_get_modules_data "
                     "or g_aot_modules_data\n",
                     candidate.c_str());
        ::dlclose(handle);
        return;
    }
    leanclr::vm::Settings::set_aot_modules_data(data);
    g_leanaot_handle = handle;
    g_leanaot_loaded = true;
    std::fprintf(stderr, "[LeanCLR] LeanAOT loaded '%s' (modules=%u, generic_methods=%u)\n",
                 candidate.c_str(), data->module_count, data->generic_method_entry_count);
#endif
}

extern "C" int proscenia_leanclr_set_aot_module_path(const char* dylib_path) {
    std::lock_guard<std::mutex> lock(g_leanaot_mutex);
    g_leanaot_dylib_path = (dylib_path && dylib_path[0]) ? dylib_path : "";
    return 0;
}

extern "C" int proscenia_leanclr_is_aot_loaded(void) {
    std::lock_guard<std::mutex> lock(g_leanaot_mutex);
    return g_leanaot_loaded ? 1 : 0;
}

extern "C" void proscenia_leanclr_set_image_decoder(proscenia_image_decode_fn fn) {
    g_host_image_decoder = fn;
    proscenia_leanclr_set_game_quirks_media(g_host_image_decoder, &g_host_opus_ops);
}

extern "C" void proscenia_leanclr_set_opus_decoder(const proscenia_opus_decoder_ops_t* ops) {
    if (ops) {
        g_host_opus_ops = *ops;
    } else {
        std::memset(&g_host_opus_ops, 0, sizeof(g_host_opus_ops));
    }
    proscenia_leanclr_set_game_quirks_media(g_host_image_decoder, &g_host_opus_ops);
}

extern "C" void proscenia_leanclr_set_steamworks_provider(
    const proscenia_steamworks_provider_t* provider) {
    if (provider && provider->abi_version == PROSCENIA_STEAMWORKS_PROVIDER_ABI_VERSION &&
        provider->struct_size >= sizeof(proscenia_steamworks_provider_t)) {
        g_steam_provider = *provider;
    } else {
        std::memset(&g_steam_provider, 0, sizeof(g_steam_provider));
    }
}

extern "C" int proscenia_leanclr_enable_wire_dllhost(const char* dylib_path, const char* dll_dir) {
    return proscenia::wire_dllhost_enable(dylib_path, dll_dir);
}

extern "C" int proscenia_leanclr_register_wire_dll_export(const char* pinvoke_key,
                                                          const char* dll_name,
                                                          const char* export_name,
                                                          const char* sig_desc) {
    return proscenia::wire_dllhost_register_pinvoke(pinvoke_key, dll_name, export_name, sig_desc);
}

extern "C" void proscenia_leanclr_shutdown_wire_dllhost(void) {
    proscenia::wire_dllhost_shutdown();
}

void posix_win32_return_zero_i32(LeanclrMethodPointer, const LeanclrMethodInfo*,
                                   const LeanclrStackObject*, LeanclrStackObject* ret,
                                   LeanclrException**) {
    if (ret) {
        const int32_t zero = 0;
        leanclr_set_return_value(ret, &zero, sizeof(zero));
    }
}

void register_posix_bcl_shims() {
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::CreateDirectoryPrivate(System.String,Interop/Kernel32/SECURITY_ATTRIBUTES&)",
        nullptr, posix_kernel32_create_directory);
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::CreateDirectory(System.String,Interop/Kernel32/SECURITY_ATTRIBUTES&)",
        nullptr, posix_kernel32_create_directory);
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::CreateDirectory", nullptr, posix_kernel32_create_directory);
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::CopyFileExPrivate(System.String,System.String,System.IntPtr,"
        "System.IntPtr,System.Int32&,System.Int32)",
        nullptr, posix_kernel32_copy_file_ex);
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::CopyFileEx", nullptr, posix_kernel32_copy_file_ex);
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::DeleteFilePrivate(System.String)", nullptr, posix_kernel32_delete_file);
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::DeleteFile", nullptr, posix_kernel32_delete_file);
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::MoveFileExPrivate(System.String,System.String,System.UInt32)", nullptr,
        posix_kernel32_move_file_ex);
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::MoveFileEx", nullptr, posix_kernel32_move_file_ex);
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::SetThreadErrorMode(System.UInt32,System.UInt32&)", nullptr,
        posix_kernel32_set_thread_error_mode);
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::GetFileAttributesExPrivate(System.String,"
        "Interop/Kernel32/GET_FILEEX_INFO_LEVELS,Interop/Kernel32/WIN32_FILE_ATTRIBUTE_DATA&)",
        nullptr, posix_kernel32_get_file_attributes_ex);
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::FindFirstFileExPrivate(System.String,"
        "Interop/Kernel32/FINDEX_INFO_LEVELS,Interop/Kernel32/WIN32_FIND_DATA&,"
        "Interop/Kernel32/FINDEX_SEARCH_OPS,System.IntPtr,System.Int32)",
        nullptr, posix_kernel32_find_first_file_ex);
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::CreateFilePrivate(System.String,System.Int32,System.IO.FileShare,"
        "Interop/Kernel32/SECURITY_ATTRIBUTES*,System.IO.FileMode,System.Int32,System.IntPtr)",
        nullptr, posix_kernel32_create_file);
    leanclr_register_pinvoke_func(
        "Interop/NtDll::NtQueryDirectoryFile(System.IntPtr,System.IntPtr,System.IntPtr,"
        "System.IntPtr,Interop/NtDll/IO_STATUS_BLOCK&,System.IntPtr,System.UInt32,"
        "Interop/NtDll/FILE_INFORMATION_CLASS,Interop/BOOLEAN,Interop/UNICODE_STRING*,"
        "Interop/BOOLEAN)",
        nullptr, posix_ntdll_no_more_files);
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::CloseHandle(System.IntPtr)", nullptr, posix_kernel32_noop_true);
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::GetTimeZoneInformation(Interop/Kernel32/TIME_ZONE_INFORMATION&)",
        nullptr, posix_kernel32_get_tz_info);
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::GetTimeZoneInformation", nullptr, posix_kernel32_get_tz_info);
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::GetDynamicTimeZoneInformation("
        "Interop/Kernel32/TIME_DYNAMIC_ZONE_INFORMATION&)",
        nullptr, posix_kernel32_get_dynamic_tz_info);
    leanclr_register_pinvoke_func(
        "Interop/Kernel32::GetDynamicTimeZoneInformation", nullptr,
        posix_kernel32_get_dynamic_tz_info);
    // Registry queries fall back cleanly to UTC / empty settings on POSIX targets.
    leanclr_register_pinvoke_func("Interop/Advapi32::RegOpenKeyEx", nullptr,
                                  posix_advapi32_reg_not_found);
    leanclr_register_pinvoke_func("Interop/Advapi32::RegQueryValueEx", nullptr,
                                  posix_advapi32_reg_not_found);
    leanclr_register_pinvoke_func("Interop/Advapi32::RegQueryInfoKey", nullptr,
                                  posix_advapi32_reg_not_found);
    leanclr_register_pinvoke_func("Interop/Advapi32::RegEnumKeyEx", nullptr,
                                  posix_advapi32_reg_no_more_items);
    leanclr_register_pinvoke_func("Interop/Advapi32::RegCloseKey", nullptr,
                                  posix_advapi32_reg_ok);
    // Common Win32 window-state queries used by Windows Unity players (e.g. minimized check).
    leanclr_register_pinvoke_func("PlatformApi::IsIconic(System.IntPtr)", nullptr,
                                  posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("PlatformApi::IsIconic", nullptr, posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("PlatformApi::FindWindow(System.String,System.String)", nullptr,
                                  posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("PlatformApi::FindWindow", nullptr, posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("user32::IsIconic", nullptr, posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("user32.dll::IsIconic", nullptr, posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("user32::FindWindow", nullptr, posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("user32.dll::FindWindow", nullptr, posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("PlatformApi::ClientToScreen", nullptr,
                                  posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("user32::ClientToScreen", nullptr, posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("user32.dll::ClientToScreen", nullptr,
                                  posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("PlatformApi::SetCursorPos", nullptr,
                                  posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("user32::SetCursorPos", nullptr, posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("user32.dll::SetCursorPos", nullptr,
                                  posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("PlatformApi::GetCursorPos", nullptr,
                                  posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("user32::GetCursorPos", nullptr, posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("user32.dll::GetCursorPos", nullptr,
                                  posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("PlatformApi::SetWindowText", nullptr,
                                  posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("user32::SetWindowText", nullptr, posix_win32_return_zero_i32);
    leanclr_register_pinvoke_func("user32.dll::SetWindowText", nullptr,
                                  posix_win32_return_zero_i32);
    auto win32_ui_lang_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                                const LeanclrStackObject*, LeanclrStackObject* ret,
                                LeanclrException**) {
        if (ret) {
            const uint32_t en_us = 0x0409u;
            leanclr_set_return_value(ret, &en_us, sizeof(en_us));
        }
    };
    leanclr_register_pinvoke_func("PlatformApi::GetUserDefaultUILanguage", nullptr,
                                  win32_ui_lang_inv);
    leanclr_register_pinvoke_func("kernel32::GetUserDefaultUILanguage", nullptr, win32_ui_lang_inv);
    leanclr_register_pinvoke_func("kernel32.dll::GetUserDefaultUILanguage", nullptr,
                                  win32_ui_lang_inv);
    auto webp_decode_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                              const LeanclrStackObject* args, LeanclrStackObject* ret,
                              LeanclrException**) {
        int32_t result = 0;
        if (g_host_image_decoder && args) {
            size_t off = 0;
            void* raw_ptr = nullptr;
            int32_t raw_len = 0;
            void* out_ptr = nullptr;
            int32_t out_len = 0;
            int32_t stride = 0;
            leanclr_get_argument(args, &off, &raw_ptr, sizeof(raw_ptr));
            leanclr_get_argument(args, &off, &raw_len, sizeof(raw_len));
            leanclr_get_argument(args, &off, &out_ptr, sizeof(out_ptr));
            leanclr_get_argument(args, &off, &out_len, sizeof(out_len));
            leanclr_get_argument(args, &off, &stride, sizeof(stride));
            int32_t w = 0, h = 0;
            if (raw_ptr && raw_len > 0 &&
                g_host_image_decoder(static_cast<const uint8_t*>(raw_ptr),
                                     static_cast<size_t>(raw_len),
                                     static_cast<uint8_t*>(out_ptr), out_len, stride, &w, &h)) {
                result = ((w & 0xFFFF) << 16) | (h & 0xFFFF);
            }
        }
        if (ret) leanclr_set_return_value(ret, &result, sizeof(result));
    };
    leanclr_register_pinvoke_func("WebP::decodewebp", nullptr, webp_decode_inv);
    auto opdec_load_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                             const LeanclrStackObject* args, LeanclrStackObject* ret,
                             LeanclrException**) {
        void* handle = nullptr;
        if (g_host_opus_ops.load && args) {
            size_t off = 0;
            void* data = nullptr;
            int32_t len = 0;
            leanclr_get_argument(args, &off, &data, sizeof(data));
            leanclr_get_argument(args, &off, &len, sizeof(len));
            if (data && len > 0) {
                handle = g_host_opus_ops.load(static_cast<const uint8_t*>(data), len);
            }
        }
        if (ret) leanclr_set_return_value(ret, &handle, sizeof(handle));
    };
    auto opdec_info_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                             const LeanclrStackObject* args, LeanclrStackObject* ret,
                             LeanclrException**) {
        int32_t ok = 0;
        if (g_host_opus_ops.info && args) {
            size_t off = 0;
            void* handle = nullptr;
            int32_t* out_samples = nullptr;
            int32_t* out_freq = nullptr;
            int32_t* out_ch = nullptr;
            leanclr_get_argument(args, &off, &handle, sizeof(handle));
            leanclr_get_argument(args, &off, &out_samples, sizeof(out_samples));
            leanclr_get_argument(args, &off, &out_freq, sizeof(out_freq));
            leanclr_get_argument(args, &off, &out_ch, sizeof(out_ch));
            if (handle) {
                ok = g_host_opus_ops.info(handle, out_samples, out_freq, out_ch);
            }
        }
        if (ret) leanclr_set_return_value(ret, &ok, sizeof(ok));
    };
    auto opdec_read_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                             const LeanclrStackObject* args, LeanclrStackObject* ret,
                             LeanclrException**) {
        int32_t read_frames = 0;
        if (g_host_opus_ops.read && args) {
            size_t off = 0;
            void* handle = nullptr;
            void* pcm_ptr = nullptr;
            int32_t max_samples = 0;
            leanclr_get_argument(args, &off, &handle, sizeof(handle));
            leanclr_get_argument(args, &off, &pcm_ptr, sizeof(pcm_ptr));
            leanclr_get_argument(args, &off, &max_samples, sizeof(max_samples));
            if (handle && pcm_ptr && max_samples > 0) {
                read_frames =
                    g_host_opus_ops.read(handle, static_cast<float*>(pcm_ptr), max_samples);
            }
        }
        if (ret) leanclr_set_return_value(ret, &read_frames, sizeof(read_frames));
    };
    auto opdec_seek_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                             const LeanclrStackObject* args, LeanclrStackObject* ret,
                             LeanclrException**) {
        int32_t ok = 0;
        if (g_host_opus_ops.seek && args) {
            size_t off = 0;
            void* handle = nullptr;
            int32_t pos = 0;
            leanclr_get_argument(args, &off, &handle, sizeof(handle));
            leanclr_get_argument(args, &off, &pos, sizeof(pos));
            if (handle) {
                ok = g_host_opus_ops.seek(handle, pos);
            }
        }
        if (ret) leanclr_set_return_value(ret, &ok, sizeof(ok));
    };
    auto opdec_free_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                             const LeanclrStackObject* args, LeanclrStackObject*,
                             LeanclrException**) {
        if (g_host_opus_ops.free_handle && args) {
            size_t off = 0;
            void* handle = nullptr;
            leanclr_get_argument(args, &off, &handle, sizeof(handle));
            if (handle) {
                g_host_opus_ops.free_handle(handle);
            }
        }
    };
    leanclr_register_pinvoke_func("OpusStream::opdec_load", nullptr, opdec_load_inv);
    leanclr_register_pinvoke_func("OpusStream::opdec_info", nullptr, opdec_info_inv);
    leanclr_register_pinvoke_func("OpusStream::opdec_read", nullptr, opdec_read_inv);
    leanclr_register_pinvoke_func("OpusStream::opdec_seek", nullptr, opdec_seek_inv);
    leanclr_register_pinvoke_func("OpusStream::opdec_free", nullptr, opdec_free_inv);
}
#endif

const char* read_cstr_or_handle(void* arg_obj, std::string& storage) {
    if (!arg_obj) return nullptr;
    auto* rt_obj = static_cast<leanclr::vm::RtObject*>(arg_obj);
    if (rt_obj->klass == leanclr::vm::Class::get_corlib_types().cls_string) {
        auto* s = static_cast<leanclr::vm::RtString*>(arg_obj);
        leanclr::utils::Utf8StringBuilder sb;
        sb.append_utf16_str(&s->first_char, static_cast<size_t>(s->length));
        sb.sure_null_terminator_but_not_append();
        storage.assign(sb.get_const_chars(), sb.length());
        return storage.c_str();
    }
    auto* klass = const_cast<leanclr::metadata::RtClass*>(rt_obj->klass);
    for (auto* k = klass; k; k = const_cast<leanclr::metadata::RtClass*>(k->parent)) {
        (void)leanclr::vm::Class::initialize_fields(k).is_ok();
    }
    if (const auto* f = leanclr::vm::Class::get_field_for_name(klass, "handle", true)) {
        void* hv = nullptr;
        if (leanclr::vm::Field::get_instance_value(f, rt_obj, &hv).is_ok()) {
            return static_cast<const char*>(hv);
        }
    }
    return nullptr;
}

constexpr const char* kSteamClientGet4[] = {
    "GetISteamUser",          "GetISteamFriends",       "GetISteamMatchmaking",
    "GetISteamMatchmakingServers",
    "GetISteamGenericInterface",
    "GetISteamUserStats",     "GetISteamApps",          "GetISteamNetworking",
    "GetISteamRemoteStorage", "GetISteamScreenshots",   "GetISteamGameSearch",
    "GetISteamHTTP",          "GetISteamController",    "GetISteamUGC",
    "GetISteamAppList",       "GetISteamMusic",         "GetISteamMusicRemote",
    "GetISteamHTMLSurface",   "GetISteamInventory",     "GetISteamVideo",
    "GetISteamParentalSettings",
    "GetISteamInput",         "GetISteamParties",       "GetISteamRemotePlay",
    "GetISteamGameServer",    "GetISteamGameServerStats",
};

template <size_t Idx>
void steam_client_get4_thunk(LeanclrMethodPointer, const LeanclrMethodInfo*,
                             const LeanclrStackObject* args, LeanclrStackObject* ret,
                             LeanclrException**) {
    void* res = nullptr;
    if (g_steam_provider.get_client_interface && args) {
        size_t off = 0;
        void* self_p = nullptr;
        int32_t user = 0, pipe = 0;
        void* ver_obj = nullptr;
        leanclr_get_argument(args, &off, &self_p, sizeof(self_p));
        leanclr_get_argument(args, &off, &user, sizeof(user));
        leanclr_get_argument(args, &off, &pipe, sizeof(pipe));
        leanclr_get_argument(args, &off, &ver_obj, sizeof(ver_obj));
        std::string ver_buf;
        const char* ver = read_cstr_or_handle(ver_obj, ver_buf);
        if (self_p && ver) {
            res = g_steam_provider.get_client_interface(g_steam_provider.ctx,
                                                        kSteamClientGet4[Idx], self_p, user, pipe,
                                                        ver);
        }
    }
    if (ret) leanclr_set_return_value(ret, &res, sizeof(res));
}

template <size_t... Idx>
void register_steam_client_get4(std::index_sequence<Idx...>) {
    auto reg = [](const char* name, LeanclrMethodInvoker inv) {
        const bool avail =
            g_steam_provider.get_client_interface &&
            (!g_steam_provider.has_client_interface ||
             g_steam_provider.has_client_interface(g_steam_provider.ctx, name) != 0);
        if (!avail) return;
        const std::string pn = std::string("Steamworks.NativeMethods::ISteamClient_") + name;
        leanclr_register_pinvoke_func(pn.c_str(), nullptr, inv);
    };
    (reg(kSteamClientGet4[Idx], &steam_client_get4_thunk<Idx>), ...);
}

void register_steamworks_pinvokes() {
    auto steam_init_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                             const LeanclrStackObject*, LeanclrStackObject* ret,
                             LeanclrException**) {
        const int32_t ok =
            (g_steam_provider.init && g_steam_provider.init(g_steam_provider.ctx) != 0) ? 1 : 0;
        if (ret) leanclr_set_return_value(ret, &ok, sizeof(ok));
    };
    auto steam_running_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                                const LeanclrStackObject*, LeanclrStackObject* ret,
                                LeanclrException**) {
        const int32_t ok = (g_steam_provider.is_steam_running &&
                            g_steam_provider.is_steam_running(g_steam_provider.ctx) != 0)
                               ? 1
                               : 0;
        if (ret) leanclr_set_return_value(ret, &ok, sizeof(ok));
    };
    auto steam_restart_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                                const LeanclrStackObject* args, LeanclrStackObject* ret,
                                LeanclrException**) {
        uint32_t app_id = 0;
        if (args) {
            size_t off = 0;
            leanclr_get_argument(args, &off, &app_id, sizeof(app_id));
        }
        const int32_t need =
            (g_steam_provider.restart_app_if_necessary &&
             g_steam_provider.restart_app_if_necessary(g_steam_provider.ctx, app_id) != 0)
                ? 1
                : 0;
        if (ret) leanclr_set_return_value(ret, &need, sizeof(need));
    };
    auto steam_shutdown_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                                 const LeanclrStackObject*, LeanclrStackObject*,
                                 LeanclrException**) {
        if (g_steam_provider.shutdown) g_steam_provider.shutdown(g_steam_provider.ctx);
    };
    auto steam_run_cb_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                               const LeanclrStackObject*, LeanclrStackObject*, LeanclrException**) {
        if (g_steam_provider.run_callbacks) g_steam_provider.run_callbacks(g_steam_provider.ctx);
    };
    auto steam_pipe_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                             const LeanclrStackObject*, LeanclrStackObject* ret,
                             LeanclrException**) {
        const int32_t p = g_steam_provider.get_h_steam_pipe
                              ? g_steam_provider.get_h_steam_pipe(g_steam_provider.ctx)
                              : 0;
        if (ret) leanclr_set_return_value(ret, &p, sizeof(p));
    };
    auto steam_user_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                             const LeanclrStackObject*, LeanclrStackObject* ret,
                             LeanclrException**) {
        const int32_t u = g_steam_provider.get_h_steam_user
                              ? g_steam_provider.get_h_steam_user(g_steam_provider.ctx)
                              : 0;
        if (ret) leanclr_set_return_value(ret, &u, sizeof(u));
    };
    auto steam_create_iface_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                                     const LeanclrStackObject* args, LeanclrStackObject* ret,
                                     LeanclrException**) {
        void* iface = nullptr;
        if (g_steam_provider.create_interface && args) {
            size_t off = 0;
            void* arg_obj = nullptr;
            leanclr_get_argument(args, &off, &arg_obj, sizeof(arg_obj));
            std::string ver_buf;
            if (const char* ver = read_cstr_or_handle(arg_obj, ver_buf)) {
                iface = g_steam_provider.create_interface(g_steam_provider.ctx, ver);
            }
        }
        if (ret) leanclr_set_return_value(ret, &iface, sizeof(iface));
    };
    auto steam_client_utils_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                                     const LeanclrStackObject* args, LeanclrStackObject* ret,
                                     LeanclrException**) {
        void* res = nullptr;
        if (g_steam_provider.get_client_utils && args) {
            size_t off = 0;
            void* self_p = nullptr;
            int32_t pipe = 0;
            void* ver_obj = nullptr;
            leanclr_get_argument(args, &off, &self_p, sizeof(self_p));
            leanclr_get_argument(args, &off, &pipe, sizeof(pipe));
            leanclr_get_argument(args, &off, &ver_obj, sizeof(ver_obj));
            std::string ver_buf;
            if (const char* ver = read_cstr_or_handle(ver_obj, ver_buf); self_p && ver) {
                res = g_steam_provider.get_client_utils(g_steam_provider.ctx, self_p, pipe, ver);
            }
        }
        if (ret) leanclr_set_return_value(ret, &res, sizeof(res));
    };
    auto steam_req_stats_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                                  const LeanclrStackObject* args, LeanclrStackObject* ret,
                                  LeanclrException**) {
        int32_t ok = 0;
        if (g_steam_provider.request_current_stats && args) {
            size_t off = 0;
            void* self_p = nullptr;
            leanclr_get_argument(args, &off, &self_p, sizeof(self_p));
            if (self_p) {
                ok = (g_steam_provider.request_current_stats(g_steam_provider.ctx, self_p) != 0)
                         ? 1
                         : 0;
            }
        }
        if (ret) leanclr_set_return_value(ret, &ok, sizeof(ok));
    };
    auto steam_noop_void = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                              const LeanclrStackObject*, LeanclrStackObject*,
                              LeanclrException**) {};

    auto steam_init_ex_inv = [](LeanclrMethodPointer, const LeanclrMethodInfo*,
                                const LeanclrStackObject*, LeanclrStackObject* ret,
                                LeanclrException**) {
        // ESteamAPIInitResult: 0 = OK, 2 = NoSteamClient.
        const int32_t rc =
            (g_steam_provider.init && g_steam_provider.init(g_steam_provider.ctx) != 0) ? 0 : 2;
        if (ret) leanclr_set_return_value(ret, &rc, sizeof(rc));
    };
    leanclr_register_pinvoke_func("Steamworks.NativeMethods::SteamAPI_Init", nullptr,
                                  steam_init_inv);
    leanclr_register_pinvoke_func("Steamworks.NativeMethods::SteamAPI_InitSafe", nullptr,
                                  steam_init_inv);
    leanclr_register_pinvoke_func("Steamworks.NativeMethods::SteamAPI_InitFlat", nullptr,
                                  steam_init_ex_inv);
    leanclr_register_pinvoke_func("Steamworks.NativeMethods::SteamInternal_SteamAPI_Init", nullptr,
                                  steam_init_ex_inv);
    leanclr_register_pinvoke_func("Steamworks.NativeMethods::SteamAPI_Shutdown", nullptr,
                                  steam_shutdown_inv);
    leanclr_register_pinvoke_func("Steamworks.NativeMethods::SteamAPI_RunCallbacks", nullptr,
                                  steam_run_cb_inv);
    leanclr_register_pinvoke_func("Steamworks.NativeMethods::SteamAPI_IsSteamRunning", nullptr,
                                  steam_running_inv);
    leanclr_register_pinvoke_func("Steamworks.NativeMethods::SteamAPI_GetHSteamPipe", nullptr,
                                  steam_pipe_inv);
    leanclr_register_pinvoke_func("Steamworks.NativeMethods::SteamAPI_GetHSteamUser", nullptr,
                                  steam_user_inv);
    leanclr_register_pinvoke_func("Steamworks.NativeMethods::SteamInternal_CreateInterface",
                                  nullptr, steam_create_iface_inv);
    if (g_steam_provider.get_client_interface) {
        register_steam_client_get4(std::make_index_sequence<sizeof(kSteamClientGet4) /
                                                            sizeof(kSteamClientGet4[0])>{});
    }
    if (g_steam_provider.get_client_utils) {
        leanclr_register_pinvoke_func("Steamworks.NativeMethods::ISteamClient_GetISteamUtils",
                                      nullptr, steam_client_utils_inv);
    }
    if (g_steam_provider.request_current_stats) {
        leanclr_register_pinvoke_func(
            "Steamworks.NativeMethods::ISteamUserStats_RequestCurrentStats", nullptr,
            steam_req_stats_inv);
    }
    if (g_steam_provider.init) {
        leanclr_register_pinvoke_func(
            "Steamworks.NativeMethods::ISteamUtils_SetWarningMessageHook", nullptr,
            steam_noop_void);
        leanclr_register_pinvoke_func(
            "Steamworks.NativeMethods::ISteamClient_SetWarningMessageHook", nullptr,
            steam_noop_void);
    }
    leanclr_register_pinvoke_func("Steamworks.NativeMethods::SteamAPI_RestartAppIfNecessary",
                                  nullptr, steam_restart_inv);
    leanclr_register_pinvoke_func("steam_api::SteamAPI_Init", nullptr, steam_init_inv);
    leanclr_register_pinvoke_func("steam_api::SteamAPI_InitSafe", nullptr, steam_init_inv);
    leanclr_register_pinvoke_func("steam_api::SteamAPI_InitFlat", nullptr, steam_init_ex_inv);
    leanclr_register_pinvoke_func("steam_api::SteamAPI_Shutdown", nullptr, steam_shutdown_inv);
    leanclr_register_pinvoke_func("steam_api::SteamAPI_RunCallbacks", nullptr, steam_run_cb_inv);
    leanclr_register_pinvoke_func("steam_api::SteamAPI_IsSteamRunning", nullptr, steam_running_inv);
    leanclr_register_pinvoke_func("steam_api::SteamAPI_RestartAppIfNecessary", nullptr,
                                  steam_restart_inv);
    leanclr_register_pinvoke_func("steam_api64::SteamAPI_Init", nullptr, steam_init_inv);
    leanclr_register_pinvoke_func("steam_api64::SteamAPI_InitSafe", nullptr, steam_init_inv);
    leanclr_register_pinvoke_func("steam_api64::SteamAPI_InitFlat", nullptr, steam_init_ex_inv);
    leanclr_register_pinvoke_func("steam_api64::SteamAPI_Shutdown", nullptr, steam_shutdown_inv);
    leanclr_register_pinvoke_func("steam_api64::SteamAPI_RunCallbacks", nullptr, steam_run_cb_inv);
    leanclr_register_pinvoke_func("steam_api64::SteamAPI_IsSteamRunning", nullptr,
                                  steam_running_inv);
    leanclr_register_pinvoke_func("steam_api64::SteamAPI_RestartAppIfNecessary", nullptr,
                                  steam_restart_inv);
}

proscenia_script_status_t lc_init(proscenia_script_host_t* host,
                               const proscenia_script_host_config_t* config,
                               proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !config) {
        set_err(out_err, "invalid arguments to leanclr init");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    if (config->abi_version != PROSCENIA_SCRIPT_ABI_VERSION ||
        config->struct_size < sizeof(proscenia_script_host_config_t)) {
        set_err(out_err, "ABI mismatch in leanclr init");
        return PROSCENIA_SCRIPT_ERR_ABI_MISMATCH;
    }

    proscenia::wire_dllhost_set_forbid_jit(config->forbid_jit != 0u);

    impl->search_dirs.clear();
    // Prioritize LeanCLR's matching Mono BCL dir before game Managed/ so BCL internal-call
    // signatures (e.g. GCHandle::GetTargetHandle Int32 vs Unity 6.3 IntPtr) match the VM.
    if (config->bcl_dir_utf8 && config->bcl_dir_utf8[0] != '\0') {
        impl->search_dirs.emplace_back(config->bcl_dir_utf8);
    }
    if (config->managed_dir_utf8 && config->managed_dir_utf8[0] != '\0') {
        impl->search_dirs.emplace_back(config->managed_dir_utf8);
    }

    {
        std::lock_guard<std::mutex> lock(g_loader_mutex);
        g_active_impl = impl;
    }

    leanclr::host::ServiceCallbacks host_cb{};
    host_cb.load_assembly = leanclr_file_loader;
    host_cb.log = [](leanclr::host::LogLevel lvl, const char* msg) {
        if (!msg) return;
        if (auto cb = g_log_callback.load(std::memory_order_acquire)) {
            cb(static_cast<int32_t>(lvl), msg);
            return;
        }
        if (lvl >= leanclr::host::LogLevel::Warning || std::getenv("PROSCENIA_TRACE_ICALLS") != nullptr) {
            std::fprintf(stderr, "[LeanCLR] %s", msg);
            const size_t n = std::strlen(msg);
            if (n == 0 || msg[n - 1] != '\n') std::fputc('\n', stderr);
        }
    };
    (void)leanclr::host::Services::configure(host_cb);
    try_load_leanaot_before_init(config);
    const int32_t rc = leanclr_initialize_runtime();
    if (rc != 0) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "leanclr_initialize_runtime failed with code %d", rc);
        set_err(out_err, msg);
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
#if !defined(_WIN32)
    register_posix_bcl_shims();
#endif
    proscenia_leanclr_register_game_quirks(g_host_image_decoder, &g_host_opus_ops);
    register_steamworks_pinvokes();
    proscenia_leanclr_register_gdiplus_shim();
#if defined(PROSCENIA_HAS_PURISM)
    proscenia_leanclr_register_purism_pinvokes();
#endif
    if (host && host->vtable && host->vtable->register_icall) {
        (void)host->vtable->register_icall(
            host, "System.Diagnostics.StackFrame::get_frame_info",
            [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
               proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
                if (out_res) {
                    out_res->kind = PROSCENIA_VAL_BOOL;
                    out_res->as.b = 0;
                }
                return PROSCENIA_SCRIPT_OK;
            },
            nullptr);
    }
    impl->initialized = true;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_shutdown(proscenia_script_host_t* host) {
    auto* impl = get_impl(host);
    if (!impl) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    for (auto& [id, gc_h] : impl->active_handles) {
        if (gc_h) {
            leanclr_release_handle(gc_h);
        }
    }
    impl->active_handles.clear();
    impl->methods.clear();
    impl->method_handles_by_ptr.clear();
    impl->classes.clear();
    impl->class_handles_by_ptr.clear();
    impl->field_defs.clear();
    impl->field_ids_by_ptr.clear();
    impl->cls_unity_object = nullptr;
    impl->cls_serialize_field = nullptr;
    impl->cls_serialize_ref = nullptr;
    impl->unity_meta_resolved = false;
    impl->assemblies.clear();
    impl->assembly_handles_by_ptr.clear();
    impl->icalls.clear();
    impl->memory_assemblies.clear();
    if (impl->initialized) {
        leanclr_shutdown_runtime();
        impl->initialized = false;
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_register_icall(proscenia_script_host_t* host, const char* signature_utf8,
                                         proscenia_icall_fn fn, void* user_data) {
    auto* impl = get_impl(host);
    if (!impl || !signature_utf8 || !fn) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    {
        std::lock_guard<std::mutex> lock(g_loader_mutex);
        auto it = impl->icalls.find(signature_utf8);
        if (it != impl->icalls.end()) {
            // Update slot in-place; LeanCLR asserts against duplicate name registration.
            it->second->host = host;
            it->second->fn = fn;
            it->second->user_data = user_data;
            return PROSCENIA_SCRIPT_OK;
        }
        auto entry = std::make_unique<RegisteredIcall>(RegisteredIcall{host, fn, user_data});
        impl->icalls.emplace(signature_utf8, std::move(entry));
    }
    leanclr_register_internal_call_func(signature_utf8, nullptr, leanclr_icall_trampoline);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_invoke_icall(proscenia_script_host_t* host, const char* signature_utf8,
                                       uint32_t argc, const proscenia_value_t* argv,
                                       proscenia_value_t* out_result, proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !signature_utf8) {
        set_err(out_err, "invalid arguments to leanclr invoke_icall");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->icalls.find(signature_utf8);
    if (it == impl->icalls.end()) {
        set_err(out_err, "icall not registered");
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    ++impl->stats.icall_invokes;
    return it->second->fn(it->second->user_data, host, argc, argv, out_result, out_err);
}

proscenia_script_status_t lc_load_assembly_bytes(proscenia_script_host_t* host,
                                              const char* assembly_name_utf8,
                                              const uint8_t* bytes, size_t size,
                                              proscenia_vm_assembly_t* out_assembly,
                                              proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !assembly_name_utf8 || !out_assembly) {
        set_err(out_err, "invalid arguments to leanclr load_assembly_bytes");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const std::string asm_name = strip_dll_ext(assembly_name_utf8);
    if (bytes && size > 0) {
        std::lock_guard<std::mutex> lock(g_loader_mutex);
        impl->memory_assemblies[asm_name] = std::vector<uint8_t>(bytes, bytes + size);
    }

    LeanclrException* ex = nullptr;
    LeanclrAssembly* ass = leanclr_load_assembly(asm_name.c_str(), &ex);
    if (ex || !ass) {
        char prefix[256];
        std::snprintf(prefix, sizeof(prefix), "leanclr_load_assembly failed for %s",
                      asm_name.c_str());
        format_exception_err(out_err, prefix, ex);
        return PROSCENIA_SCRIPT_ERR_IO;
    }
    if (auto ait = impl->assembly_handles_by_ptr.find(ass);
        ait != impl->assembly_handles_by_ptr.end()) {
        *out_assembly = ait->second;
        return PROSCENIA_SCRIPT_OK;
    }
    const proscenia_vm_assembly_t handle = impl->next_handle_id++;
    impl->assemblies.emplace(handle, ass);
    impl->assembly_handles_by_ptr.emplace(ass, handle);
    impl->stats.loaded_assemblies = impl->assemblies.size();
    *out_assembly = handle;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_load_assembly_file(proscenia_script_host_t* host, const char* path_utf8,
                                             proscenia_vm_assembly_t* out_assembly,
                                             proscenia_error_buf_t* out_err) {
    if (!path_utf8 || !out_assembly) {
        set_err(out_err, "invalid arguments to leanclr load_assembly_file");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const fs::path p(path_utf8);
    std::string asm_name = strip_dll_ext(p.filename().string());
    if (fs::is_regular_file(p)) {
        std::ifstream ifs(p, std::ios::binary | std::ios::ate);
        if (ifs.is_open()) {
            const auto sz = ifs.tellg();
            if (sz > 0) {
                std::vector<uint8_t> buf(static_cast<size_t>(sz));
                ifs.seekg(0, std::ios::beg);
                if (ifs.read(reinterpret_cast<char*>(buf.data()), sz)) {
                    return lc_load_assembly_bytes(host, asm_name.c_str(), buf.data(), buf.size(),
                                                  out_assembly, out_err);
                }
            }
        }
    }
    return lc_load_assembly_bytes(host, asm_name.c_str(), nullptr, 0, out_assembly, out_err);
}

proscenia_script_status_t lc_find_class(proscenia_script_host_t* host, proscenia_vm_assembly_t assembly,
                                     const char* namespace_utf8, const char* class_name_utf8,
                                     proscenia_vm_class_t* out_class) {
    auto* impl = get_impl(host);
    if (!impl || !class_name_utf8 || !out_class) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->assemblies.find(assembly);
    if (it == impl->assemblies.end()) {
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    LeanclrModuleDef* mod = leanclr_get_module_by_assembly(it->second);
    if (!mod) {
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    std::string full_name =
        (namespace_utf8 && namespace_utf8[0] != '\0')
            ? (std::string(namespace_utf8) + "." + class_name_utf8)
            : std::string(class_name_utf8);
    LeanclrException* ex = nullptr;
    LeanclrClass* klass = leanclr_get_class_by_name(mod, full_name.c_str(), false, &ex);
    if (ex || !klass) {
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    const auto* rt_klass = reinterpret_cast<const leanclr::metadata::RtClass*>(klass);
    if (auto cit = impl->class_handles_by_ptr.find(rt_klass);
        cit != impl->class_handles_by_ptr.end()) {
        *out_class = cit->second;
        return PROSCENIA_SCRIPT_OK;
    }
    const proscenia_vm_class_t h = impl->next_handle_id++;
    impl->classes.emplace(h, klass);
    impl->class_handles_by_ptr.emplace(rt_klass, h);
    *out_class = h;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_find_method(proscenia_script_host_t* host, proscenia_vm_class_t klass_h,
                                      const char* method_name_utf8, uint32_t param_count,
                                      proscenia_vm_method_t* out_method) {
    auto* impl = get_impl(host);
    if (!impl || !method_name_utf8 || !out_method) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->classes.find(klass_h);
    if (it == impl->classes.end()) {
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    LeanclrException* ex = nullptr;
    const LeanclrMethodInfo* m = nullptr;
    if (param_count == UINT32_MAX) {
        m = leanclr_get_class_method_by_name(it->second, method_name_utf8, &ex);
    } else {
        const auto* cur = reinterpret_cast<const leanclr::metadata::RtClass*>(it->second);
        for (int depth = 0; cur && depth < 32 && !m; ++depth) {
            const LeanclrMethodInfo** methods = nullptr;
            size_t count = 0;
            ex = nullptr;
            leanclr_get_class_methods(
                const_cast<LeanclrClass*>(reinterpret_cast<const LeanclrClass*>(cur)), &methods,
                &count, &ex);
            if (!ex && methods) {
                for (size_t i = 0; i < count; ++i) {
                    const auto* rt_m =
                        reinterpret_cast<const leanclr::metadata::RtMethodInfo*>(methods[i]);
                    if (rt_m && rt_m->name && std::strcmp(rt_m->name, method_name_utf8) == 0 &&
                        static_cast<uint32_t>(rt_m->parameter_count) == param_count) {
                        m = methods[i];
                        break;
                    }
                }
            }
            cur = cur->parent;
        }
    }
    if (ex || !m) {
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    if (auto mit = impl->method_handles_by_ptr.find(m);
        mit != impl->method_handles_by_ptr.end()) {
        *out_method = mit->second;
        return PROSCENIA_SCRIPT_OK;
    }
    const proscenia_vm_method_t h = impl->next_handle_id++;
    impl->methods.emplace(h, m);
    impl->method_handles_by_ptr.emplace(m, h);
    *out_method = h;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_create_object(proscenia_script_host_t* host, proscenia_vm_class_t klass_h,
                                        proscenia_vm_object_t* out_object,
                                        proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_object) {
        set_err(out_err, "invalid arguments to leanclr create_object");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->classes.find(klass_h);
    if (it == impl->classes.end()) {
        set_err(out_err, "class handle not found");
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    auto* rt_klass = reinterpret_cast<const leanclr::metadata::RtClass*>(it->second);
    auto obj_r = LEANCLR_NEWOBJ_INTERNAL(rt_klass, "lc_create_object");
    if (obj_r.is_err() || !obj_r.unwrap()) {
        set_err(out_err, "leanclr object allocation failed");
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    *out_object = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(obj_r.unwrap()));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_retain_handle(proscenia_script_host_t* host, proscenia_vm_object_t obj,
                                        int32_t /*is_weak*/, proscenia_vm_gc_handle_t* out_handle) {
    auto* impl = get_impl(host);
    if (!impl || !out_handle || obj == PROSCENIA_VM_HANDLE_NULL) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* rt_obj = reinterpret_cast<leanclr::vm::RtObject*>(static_cast<uintptr_t>(obj));
    if (!rt_obj->klass) {
        if (auto cb = g_log_callback.load(std::memory_order_acquire)) {
            cb(static_cast<int32_t>(leanclr::host::LogLevel::Error),
               "lc_retain_handle rejected object with null klass");
        }
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    void* gc_h = leanclr_retain_object(rt_obj);
    if (!gc_h) {
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    const proscenia_vm_gc_handle_t h = impl->next_handle_id++;
    impl->active_handles.emplace(h, gc_h);
    *out_handle = h;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_release_handle(proscenia_script_host_t* host,
                                         proscenia_vm_gc_handle_t handle) {
    auto* impl = get_impl(host);
    if (!impl) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->active_handles.find(handle);
    if (it != impl->active_handles.end()) {
        leanclr_release_handle(it->second);
        impl->active_handles.erase(it);
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_resolve_handle(proscenia_script_host_t* host, proscenia_vm_gc_handle_t handle,
                                         proscenia_vm_object_t* out_obj) {
    auto* impl = get_impl(host);
    if (!impl || !out_obj) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->active_handles.find(handle);
    if (it == impl->active_handles.end()) {
        *out_obj = PROSCENIA_VM_HANDLE_NULL;
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    void* target = leanclr_handle_target(it->second);
    *out_obj = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(target));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_invoke_method(proscenia_script_host_t* host, proscenia_vm_method_t method_h,
                                        proscenia_vm_object_t instance_or_null, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_result,
                                        proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl) {
        set_err(out_err, "invalid host in leanclr invoke_method");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->methods.find(method_h);
    if (it == impl->methods.end()) {
        set_err(out_err, "method handle not found");
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    const LeanclrMethodInfo* m = it->second;
    const size_t arg_slots = leanclr_get_total_arg_stack_object_size(m);
    const size_t ret_slots = leanclr_get_return_value_stack_object_size(m);
    std::vector<uint64_t> arg_buf(arg_slots > 0 ? arg_slots : 1u, 0u);
    std::vector<uint64_t> ret_buf(ret_slots > 0 ? ret_slots : 1u, 0u);

    auto* stack_args = reinterpret_cast<LeanclrStackObject*>(arg_buf.data());
    auto* stack_ret = reinterpret_cast<LeanclrStackObject*>(ret_buf.data());
    size_t off = 0;
    if (instance_or_null != PROSCENIA_VM_HANDLE_NULL) {
        void* ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(instance_or_null));
        leanclr_push_argument(stack_args, &off, &ptr, sizeof(ptr));
    }
    for (uint32_t i = 0; i < argc; ++i) {
        const auto& v = argv[i];
        switch (v.kind) {
            case PROSCENIA_VAL_BOOL: leanclr_push_argument(stack_args, &off, &v.as.b, sizeof(int32_t)); break;
            case PROSCENIA_VAL_I32: leanclr_push_argument(stack_args, &off, &v.as.i32, sizeof(int32_t)); break;
            case PROSCENIA_VAL_I64: leanclr_push_argument(stack_args, &off, &v.as.i64, sizeof(int64_t)); break;
            case PROSCENIA_VAL_U32: leanclr_push_argument(stack_args, &off, &v.as.u32, sizeof(uint32_t)); break;
            case PROSCENIA_VAL_U64: leanclr_push_argument(stack_args, &off, &v.as.u64, sizeof(uint64_t)); break;
            case PROSCENIA_VAL_F32: leanclr_push_argument(stack_args, &off, &v.as.f32, sizeof(float)); break;
            case PROSCENIA_VAL_F64: leanclr_push_argument(stack_args, &off, &v.as.f64, sizeof(double)); break;
            case PROSCENIA_VAL_PTR: leanclr_push_argument(stack_args, &off, &v.as.ptr, sizeof(void*)); break;
            case PROSCENIA_VAL_OBJECT: {
                void* p = reinterpret_cast<void*>(static_cast<uintptr_t>(v.as.obj));
                leanclr_push_argument(stack_args, &off, &p, sizeof(void*));
                break;
            }
            case PROSCENIA_VAL_UTF8_VIEW: {
                auto* s = v.as.utf8.data
                              ? leanclr::vm::String::create_string_from_utf8chars(
                                    v.as.utf8.data, static_cast<int32_t>(v.as.utf8.length))
                              : nullptr;
                void* p = s;
                leanclr_push_argument(stack_args, &off, &p, sizeof(void*));
                break;
            }
            case PROSCENIA_VAL_VEC2:
                if (off + sizeof(v.as.v2) <= arg_buf.size() * sizeof(uint64_t)) {
                    leanclr_push_argument(stack_args, &off, &v.as.v2, sizeof(v.as.v2));
                } else {
                    set_err(out_err, "VEC2 argument overflow in LeanCLR invoke");
                    return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
                }
                break;
            default:
                set_err(out_err, "unsupported argument value kind for LeanCLR invoke");
                return PROSCENIA_SCRIPT_ERR_UNSUPPORTED;
        }
    }

    LeanclrException* ex = nullptr;
    leanclr_invoke_with_buffer(m, stack_args, stack_ret, &ex);
    ++impl->stats.method_invokes;
    if (ex) {
        format_exception_err(out_err, "managed exception raised inside LeanCLR", ex);
        return PROSCENIA_SCRIPT_ERR_EXCEPTION;
    }
    if (out_result) {
        out_result->kind = PROSCENIA_VAL_VOID;
        const auto* rt_m = reinterpret_cast<const leanclr::metadata::RtMethodInfo*>(m);
        if (ret_slots > 0 && rt_m && rt_m->return_type) {
            switch (rt_m->return_type->ele_type) {
                case leanclr::metadata::RtElementType::Void:
                    break;
                case leanclr::metadata::RtElementType::Boolean: {
                    int32_t b = 0;
                    leanclr_get_return_value(stack_ret, &b, sizeof(b));
                    out_result->kind = PROSCENIA_VAL_BOOL;
                    out_result->as.b = b ? 1 : 0;
                    break;
                }
                case leanclr::metadata::RtElementType::I1:
                case leanclr::metadata::RtElementType::I2:
                case leanclr::metadata::RtElementType::I4: {
                    int32_t v = 0;
                    leanclr_get_return_value(stack_ret, &v, sizeof(v));
                    out_result->kind = PROSCENIA_VAL_I32;
                    out_result->as.i32 = v;
                    break;
                }
                case leanclr::metadata::RtElementType::U1:
                case leanclr::metadata::RtElementType::U2:
                case leanclr::metadata::RtElementType::Char:
                case leanclr::metadata::RtElementType::U4: {
                    uint32_t v = 0;
                    leanclr_get_return_value(stack_ret, &v, sizeof(v));
                    out_result->kind = PROSCENIA_VAL_U32;
                    out_result->as.u32 = v;
                    break;
                }
                case leanclr::metadata::RtElementType::I8: {
                    int64_t v = 0;
                    leanclr_get_return_value(stack_ret, &v, sizeof(v));
                    out_result->kind = PROSCENIA_VAL_I64;
                    out_result->as.i64 = v;
                    break;
                }
                case leanclr::metadata::RtElementType::R4: {
                    float v = 0.0f;
                    leanclr_get_return_value(stack_ret, &v, sizeof(v));
                    out_result->kind = PROSCENIA_VAL_F32;
                    out_result->as.f32 = v;
                    break;
                }
                case leanclr::metadata::RtElementType::R8: {
                    double v = 0.0;
                    leanclr_get_return_value(stack_ret, &v, sizeof(v));
                    out_result->kind = PROSCENIA_VAL_F64;
                    out_result->as.f64 = v;
                    break;
                }
                case leanclr::metadata::RtElementType::U8: {
                    uint64_t v = 0;
                    leanclr_get_return_value(stack_ret, &v, sizeof(v));
                    out_result->kind = PROSCENIA_VAL_U64;
                    out_result->as.u64 = v;
                    break;
                }
                default: {
                    const auto ret_et = rt_m->return_type->ele_type;
                    bool is_ref =
                        (ret_et == leanclr::metadata::RtElementType::Class ||
                         ret_et == leanclr::metadata::RtElementType::Object ||
                         ret_et == leanclr::metadata::RtElementType::String ||
                         ret_et == leanclr::metadata::RtElementType::Array ||
                         ret_et == leanclr::metadata::RtElementType::SZArray);
                    if (!is_ref && ret_et == leanclr::metadata::RtElementType::GenericInst) {
                        auto rcls_r = leanclr::vm::Class::get_class_from_typesig(rt_m->return_type);
                        is_ref = rcls_r.is_ok() && rcls_r.unwrap() &&
                                 !leanclr::vm::Class::is_value_type(rcls_r.unwrap());
                    }
                    if (is_ref) {
                        void* p = nullptr;
                        leanclr_get_return_value(stack_ret, &p, sizeof(void*));
                        out_result->kind = PROSCENIA_VAL_OBJECT;
                        out_result->as.obj =
                            static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(p));
                    } else if (ret_et == leanclr::metadata::RtElementType::Ptr ||
                               ret_et == leanclr::metadata::RtElementType::ByRef ||
                               ret_et == leanclr::metadata::RtElementType::I ||
                               ret_et == leanclr::metadata::RtElementType::U) {
                        void* p = nullptr;
                        leanclr_get_return_value(stack_ret, &p, sizeof(void*));
                        out_result->kind = PROSCENIA_VAL_PTR;
                        out_result->as.ptr = p;
                    } else if (ret_et == leanclr::metadata::RtElementType::ValueType &&
                               ret_slots == 1u) {
                        auto rcls_r = leanclr::vm::Class::get_class_from_typesig(rt_m->return_type);
                        if (rcls_r.is_ok() && rcls_r.unwrap() &&
                            leanclr::vm::Class::is_enum_type(rcls_r.unwrap())) {
                            int32_t v = 0;
                            leanclr_get_return_value(stack_ret, &v, sizeof(v));
                            out_result->kind = PROSCENIA_VAL_I32;
                            out_result->as.i32 = v;
                        }
                    }
                    break;
                }
            }
        }
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_collect_garbage(proscenia_script_host_t* host, int32_t full_collection) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    if (leanclr_gc_begin(0u)) {
        const uint32_t budget = full_collection ? 0u : 1024u;
        int32_t status = 1;
        for (int i = 0; i < (full_collection ? 10000 : 1) && (status == 1 || status == 2); ++i) {
            status = leanclr_gc_step(0u, budget);
        }
    }
    ++impl->stats.gc_collections;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_get_stats(proscenia_script_host_t* host, proscenia_script_stats_t* out_stats) {
    auto* impl = get_impl(host);
    if (!impl || !out_stats) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    *out_stats = impl->stats;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_attach_thread(proscenia_script_host_t*) {
    return leanclr_attach_thread() ? PROSCENIA_SCRIPT_OK : PROSCENIA_SCRIPT_ERR_INTERNAL;
}

proscenia_script_status_t lc_detach_thread(proscenia_script_host_t*) {
    return leanclr_detach_thread() ? PROSCENIA_SCRIPT_OK : PROSCENIA_SCRIPT_ERR_INTERNAL;
}

proscenia_script_status_t lc_set_field_ptr(proscenia_script_host_t* host, proscenia_vm_object_t obj,
                                        const char* field_name_utf8, void* ptr_value) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || !field_name_utf8) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* rt_obj = reinterpret_cast<leanclr::vm::RtObject*>(static_cast<uintptr_t>(obj));
    if (!rt_obj || !rt_obj->klass) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* klass = const_cast<leanclr::metadata::RtClass*>(rt_obj->klass);
    for (auto* k = klass; k; k = const_cast<leanclr::metadata::RtClass*>(k->parent)) {
        auto ir = leanclr::vm::Class::initialize_fields(k);
        (void)ir.is_ok();
    }
    const auto* field = leanclr::vm::Class::get_field_for_name(klass, field_name_utf8, true);
    if (!field) {
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    auto res = leanclr::vm::Field::set_instance_value(field, rt_obj, &ptr_value);
    return res.is_ok() ? PROSCENIA_SCRIPT_OK : PROSCENIA_SCRIPT_ERR_INTERNAL;
}

proscenia_script_status_t lc_get_field_ptr(proscenia_script_host_t* host, proscenia_vm_object_t obj,
                                        const char* field_name_utf8, void** out_ptr_value) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || !field_name_utf8 ||
        !out_ptr_value) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* rt_obj = reinterpret_cast<leanclr::vm::RtObject*>(static_cast<uintptr_t>(obj));
    if (!rt_obj || !rt_obj->klass) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* klass = const_cast<leanclr::metadata::RtClass*>(rt_obj->klass);
    for (auto* k = klass; k; k = const_cast<leanclr::metadata::RtClass*>(k->parent)) {
        auto ir = leanclr::vm::Class::initialize_fields(k);
        (void)ir.is_ok();
    }
    const auto* field = leanclr::vm::Class::get_field_for_name(klass, field_name_utf8, true);
    if (!field) {
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    void* val = nullptr;
    auto res = leanclr::vm::Field::get_instance_value(field, rt_obj, &val);
    if (!res.is_ok()) {
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    *out_ptr_value = val;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_get_array_data(proscenia_script_host_t* host, proscenia_vm_object_t array_obj,
                                         const void** out_data, size_t* out_length,
                                         size_t* out_elem_size) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || array_obj == PROSCENIA_VM_HANDLE_NULL || !out_data ||
        !out_length || !out_elem_size) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* arr = reinterpret_cast<leanclr::vm::RtArray*>(static_cast<uintptr_t>(array_obj));
    if (!arr || !arr->klass || !leanclr::vm::Class::is_array_or_szarray(arr->klass)) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const int32_t len = leanclr::vm::Array::get_array_length(arr);
    if (len < 0) {
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    *out_data = leanclr::vm::Array::get_array_data_start_as<uint8_t>(arr);
    *out_length = static_cast<size_t>(len);
    *out_elem_size = leanclr::vm::Array::get_array_element_size(arr);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_write_array_data(proscenia_script_host_t* host,
                                              proscenia_vm_object_t array_obj,
                                              size_t element_offset, const void* src_data,
                                              size_t byte_length) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || array_obj == PROSCENIA_VM_HANDLE_NULL ||
        (byte_length > 0u && !src_data)) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* arr = reinterpret_cast<leanclr::vm::RtArray*>(static_cast<uintptr_t>(array_obj));
    if (!arr || !arr->klass || !leanclr::vm::Class::is_array_or_szarray(arr->klass)) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const int32_t len = leanclr::vm::Array::get_array_length(arr);
    const size_t elem_size = leanclr::vm::Array::get_array_element_size(arr);
    if (len < 0 || elem_size == 0u) {
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    if (element_offset > static_cast<size_t>(len)) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const size_t rem_elems = static_cast<size_t>(len) - element_offset;
    if (byte_length > rem_elems * elem_size) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    if (byte_length > 0u) {
        auto* dst =
            leanclr::vm::Array::get_array_data_start_as<uint8_t>(arr) + element_offset * elem_size;
        std::memcpy(dst, src_data, byte_length);
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_get_field_bytes(proscenia_script_host_t* host, proscenia_vm_object_t obj,
                                          const char* field_name_utf8, void* out_buf,
                                          size_t buf_size, size_t* out_size) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || !field_name_utf8) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* rt_obj = reinterpret_cast<leanclr::vm::RtObject*>(static_cast<uintptr_t>(obj));
    if (!rt_obj || !rt_obj->klass) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    auto* klass = const_cast<leanclr::metadata::RtClass*>(rt_obj->klass);
    for (auto* k = klass; k; k = const_cast<leanclr::metadata::RtClass*>(k->parent)) {
        (void)leanclr::vm::Class::initialize_fields(k).is_ok();
    }
    const auto* field = leanclr::vm::Class::get_field_for_name(klass, field_name_utf8, true);
    if (!field) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    auto fsz_r = leanclr::vm::Field::get_field_size(field);
    if (fsz_r.is_err()) return PROSCENIA_SCRIPT_ERR_INTERNAL;
    const size_t fsz = fsz_r.unwrap();
    if (out_size) *out_size = fsz;
    if (!out_buf || buf_size < fsz) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    return leanclr::vm::Field::get_instance_value(field, rt_obj, out_buf).is_ok()
               ? PROSCENIA_SCRIPT_OK
               : PROSCENIA_SCRIPT_ERR_INTERNAL;
}

proscenia_script_status_t lc_create_byte_array(proscenia_script_host_t* host, const uint8_t* data,
                                            size_t length, proscenia_vm_object_t* out_array,
                                            proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_array) {
        set_err(out_err, "invalid arguments to leanclr create_byte_array");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* byte_klass = leanclr::vm::Class::get_corlib_types().cls_byte;
    if (!byte_klass) {
        set_err(out_err, "corlib System.Byte class unavailable");
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    auto arr_r = LEANCLR_NEW_SZARRAY_FROM_ELE_KLASS_INTERNAL(
        byte_klass, static_cast<int32_t>(length), "lc_create_byte_array");
    if (arr_r.is_err() || !arr_r.unwrap()) {
        set_err(out_err, "leanclr byte[] allocation failed");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    auto* arr = arr_r.unwrap();
    if (data && length > 0) {
        std::memcpy(leanclr::vm::Array::get_array_data_start_as<uint8_t>(arr), data, length);
    }
    *out_array = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(arr));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_create_object_from_type(proscenia_script_host_t* host,
                                                  proscenia_vm_object_t system_type_obj,
                                                  proscenia_vm_object_t* out_object,
                                                  proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || system_type_obj == PROSCENIA_VM_HANDLE_NULL || !out_object) {
        set_err(out_err, "invalid arguments to leanclr create_object_from_type");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* rt_type =
        reinterpret_cast<leanclr::vm::RtReflectionType*>(static_cast<uintptr_t>(system_type_obj));
    if (!rt_type || !rt_type->type_handle) {
        set_err(out_err, "System.Type handle missing type_handle");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto obj_r =
        LEANCLR_CREATE_INSTANCE_INTERNAL(rt_type->type_handle, "lc_create_object_from_type");
    if (obj_r.is_err() || !obj_r.unwrap()) {
        set_err(out_err, "leanclr create_instance failed");
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    auto* obj = obj_r.unwrap();

    // Invoke parameterless .ctor if present so inline field initializers execute.
    auto* klass = const_cast<leanclr::metadata::RtClass*>(obj->klass);
    if (klass) {
        auto mr = leanclr::vm::Class::initialize_methods(klass);
        (void)mr.is_ok();
        for (uint32_t i = 0; i < klass->method_count; ++i) {
            const auto* m = klass->methods[i];
            if (m && m->name && std::strcmp(m->name, ".ctor") == 0 && m->parameter_count == 0u &&
                ((m->flags & 0x0010u) == 0u)) {
                uint64_t arg_slot = reinterpret_cast<uintptr_t>(obj);
                uint64_t ret_slot = 0;
                LeanclrException* ex = nullptr;
                leanclr_invoke_with_buffer(
                    reinterpret_cast<const LeanclrMethodInfo*>(m),
                    reinterpret_cast<const LeanclrStackObject*>(&arg_slot),
                    reinterpret_cast<LeanclrStackObject*>(&ret_slot), &ex);
                if (ex) {
                    format_exception_err(out_err, "ctor exception in create_object_from_type", ex);
                    return PROSCENIA_SCRIPT_ERR_EXCEPTION;
                }
                break;
            }
        }
    }

    *out_object = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(obj));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_set_field_object(proscenia_script_host_t* host, proscenia_vm_object_t obj,
                                           const char* field_name_utf8,
                                           proscenia_vm_object_t value_obj) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || !field_name_utf8) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* rt_obj = reinterpret_cast<leanclr::vm::RtObject*>(static_cast<uintptr_t>(obj));
    if (!rt_obj || !rt_obj->klass) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* klass = const_cast<leanclr::metadata::RtClass*>(rt_obj->klass);
    for (auto* k = klass; k; k = const_cast<leanclr::metadata::RtClass*>(k->parent)) {
        auto ir = leanclr::vm::Class::initialize_fields(k);
        (void)ir.is_ok();
    }
    const auto* field = leanclr::vm::Class::get_field_for_name(klass, field_name_utf8, true);
    if (!field) {
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    void* val_ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(value_obj));
    auto res = leanclr::vm::Field::set_instance_value(field, rt_obj, &val_ptr);
    return res.is_ok() ? PROSCENIA_SCRIPT_OK : PROSCENIA_SCRIPT_ERR_INTERNAL;
}

proscenia_script_status_t lc_create_string(proscenia_script_host_t* host, proscenia_utf8_view_t utf8,
                                       proscenia_vm_object_t* out_string,
                                       proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_string) {
        set_err(out_err, "invalid arguments to leanclr create_string");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* s = utf8.data ? leanclr::vm::String::create_string_from_utf8chars(
                              utf8.data, static_cast<int32_t>(utf8.length))
                        : leanclr::vm::String::create_string_from_utf8chars("", 0);
    if (!s) {
        set_err(out_err, "leanclr string allocation failed");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    *out_string = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(s));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_create_float_array(proscenia_script_host_t* host, size_t length,
                                             proscenia_vm_object_t* out_array,
                                             proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_array) {
        set_err(out_err, "invalid arguments to leanclr create_float_array");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* single_klass = leanclr::vm::Class::get_corlib_types().cls_single;
    if (!single_klass) {
        set_err(out_err, "corlib System.Single class unavailable");
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    auto arr_r = LEANCLR_NEW_SZARRAY_FROM_ELE_KLASS_INTERNAL(
        single_klass, static_cast<int32_t>(length), "lc_create_float_array");
    if (arr_r.is_err() || !arr_r.unwrap()) {
        set_err(out_err, "leanclr float[] allocation failed");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    auto* arr = arr_r.unwrap();
    if (length > 0) {
        std::memset(leanclr::vm::Array::get_array_data_start_as<float>(arr), 0,
                    length * sizeof(float));
    }
    *out_array = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(arr));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_create_string_array(proscenia_script_host_t* host,
                                              const proscenia_utf8_view_t* items, size_t count,
                                              proscenia_vm_object_t* out_array,
                                              proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_array) {
        set_err(out_err, "invalid arguments to leanclr create_string_array");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* str_klass = leanclr::vm::Class::get_corlib_types().cls_string;
    if (!str_klass) {
        set_err(out_err, "corlib System.String class unavailable");
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    auto arr_r = LEANCLR_NEW_SZARRAY_FROM_ELE_KLASS_INTERNAL(
        str_klass, static_cast<int32_t>(count), "lc_create_string_array");
    if (arr_r.is_err() || !arr_r.unwrap()) {
        set_err(out_err, "leanclr string[] allocation failed");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    auto* arr = arr_r.unwrap();
    for (size_t i = 0; i < count; ++i) {
        auto* s = (items && items[i].data)
                      ? leanclr::vm::String::create_string_from_utf8chars(
                            items[i].data, static_cast<int32_t>(items[i].length))
                      : leanclr::vm::String::create_string_from_utf8chars("", 0);
        leanclr::vm::Array::set_array_data_at<leanclr::vm::RtString*>(arr, static_cast<int32_t>(i),
                                                                      s);
    }
    *out_array = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(arr));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_get_gc_handle_intptr(proscenia_script_host_t* host,
                                               proscenia_vm_gc_handle_t handle, void** out_intptr) {
    auto* impl = get_impl(host);
    if (!impl || !out_intptr) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->active_handles.find(handle);
    if (it == impl->active_handles.end() || !it->second) {
        *out_intptr = nullptr;
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    const auto id = leanclr::vm::GCHandle::get_handle_id(it->second);
    *out_intptr = reinterpret_cast<void*>(static_cast<uintptr_t>(id));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_is_instance_of_type(proscenia_script_host_t* host, proscenia_vm_object_t obj,
                                              proscenia_vm_object_t system_type_obj,
                                              int32_t* out_is_instance) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_is_instance) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    *out_is_instance = 0;
    if (obj == PROSCENIA_VM_HANDLE_NULL || system_type_obj == PROSCENIA_VM_HANDLE_NULL) {
        return PROSCENIA_SCRIPT_OK;
    }
    auto* rt_obj = reinterpret_cast<leanclr::vm::RtObject*>(static_cast<uintptr_t>(obj));
    auto* rt_type =
        reinterpret_cast<leanclr::vm::RtReflectionType*>(static_cast<uintptr_t>(system_type_obj));
    if (!rt_obj || !rt_obj->klass || !rt_type || !rt_type->type_handle) {
        return PROSCENIA_SCRIPT_OK;
    }
    auto klass_r = leanclr::vm::Class::get_class_from_typesig(rt_type->type_handle);
    if (klass_r.is_err() || !klass_r.unwrap()) {
        return PROSCENIA_SCRIPT_OK;
    }
    *out_is_instance = leanclr::vm::Object::is_inst(rt_obj, klass_r.unwrap()) ? 1 : 0;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_vm_class_t intern_class_handle(LeanClrImpl* impl, const leanclr::metadata::RtClass* klass) {
    if (!impl || !klass) return PROSCENIA_VM_HANDLE_NULL;
    if (auto it = impl->class_handles_by_ptr.find(klass); it != impl->class_handles_by_ptr.end()) {
        return it->second;
    }
    const proscenia_vm_class_t h = impl->next_handle_id++;
    impl->classes.emplace(h, const_cast<LeanclrClass*>(reinterpret_cast<const LeanclrClass*>(klass)));
    impl->class_handles_by_ptr.emplace(klass, h);
    return h;
}

uint32_t intern_field_id(LeanClrImpl* impl, const leanclr::metadata::RtFieldInfo* field) {
    if (auto it = impl->field_ids_by_ptr.find(field); it != impl->field_ids_by_ptr.end()) {
        return it->second;
    }
    const uint32_t id = static_cast<uint32_t>(impl->field_defs.size() + 1u);
    impl->field_defs.push_back(field);
    impl->field_ids_by_ptr.emplace(field, id);
    return id;
}

void ensure_unity_meta_classes(LeanClrImpl* impl) {
    if (!impl || impl->unity_meta_resolved) return;
    impl->unity_meta_resolved = true;
    LeanclrException* ex = nullptr;
    LeanclrAssembly* core = leanclr_load_assembly("UnityEngine.CoreModule", &ex);
    if (ex || !core) return;
    LeanclrModuleDef* mod = leanclr_get_module_by_assembly(core);
    if (!mod) return;
    ex = nullptr;
    impl->cls_unity_object = reinterpret_cast<const leanclr::metadata::RtClass*>(
        leanclr_get_class_by_name(mod, "UnityEngine.Object", false, &ex));
    ex = nullptr;
    impl->cls_serialize_field = reinterpret_cast<const leanclr::metadata::RtClass*>(
        leanclr_get_class_by_name(mod, "UnityEngine.SerializeField", false, &ex));
    ex = nullptr;
    impl->cls_serialize_ref = reinterpret_cast<const leanclr::metadata::RtClass*>(
        leanclr_get_class_by_name(mod, "UnityEngine.SerializeReference", false, &ex));
}

bool is_unity_serialization_base_stop(const leanclr::metadata::RtClass* k) {
    if (!k || !k->name) return true;
    const char* ns = k->namespaze ? k->namespaze : "";
    if (std::strcmp(ns, "System") == 0 &&
        (std::strcmp(k->name, "Object") == 0 || std::strcmp(k->name, "ValueType") == 0)) {
        return true;
    }
    if (std::strcmp(ns, "UnityEngine") == 0 &&
        (std::strcmp(k->name, "Object") == 0 || std::strcmp(k->name, "ScriptableObject") == 0 ||
         std::strcmp(k->name, "MonoBehaviour") == 0 || std::strcmp(k->name, "Behaviour") == 0 ||
         std::strcmp(k->name, "Component") == 0)) {
        return true;
    }
    return false;
}

bool is_builtin_unity_struct(const leanclr::metadata::RtClass* k) {
    if (!k || !k->namespaze || !k->name) return false;
    if (std::strcmp(k->namespaze, "UnityEngine") != 0) return false;
    return std::strcmp(k->name, "Vector2") == 0 || std::strcmp(k->name, "Vector3") == 0 ||
           std::strcmp(k->name, "Vector4") == 0 || std::strcmp(k->name, "Quaternion") == 0 ||
           std::strcmp(k->name, "Color") == 0 || std::strcmp(k->name, "Color32") == 0 ||
           std::strcmp(k->name, "Rect") == 0 || std::strcmp(k->name, "RectInt") == 0 ||
           std::strcmp(k->name, "Vector2Int") == 0 || std::strcmp(k->name, "Vector3Int") == 0 ||
           std::strcmp(k->name, "LayerMask") == 0 || std::strcmp(k->name, "Bounds") == 0 ||
           std::strcmp(k->name, "BoundsInt") == 0 || std::strcmp(k->name, "Matrix4x4") == 0;
}

bool is_list_generic_inst(const leanclr::metadata::RtClass* k,
                          const leanclr::metadata::RtTypeSig** out_elem_sig) {
    if (!k || !leanclr::vm::Class::is_generic_inst(k) || !k->by_val ||
        !k->by_val->data.generic_class) {
        return false;
    }
    const auto* gcls = k->by_val->data.generic_class;
    if (!gcls->cache_base_klass || !gcls->class_inst || gcls->class_inst->generic_arg_count != 1u) {
        return false;
    }
    const auto* base = gcls->cache_base_klass;
    const char* ns = base->namespaze ? base->namespaze : "";
    const char* name = base->name ? base->name : "";
    if (std::strcmp(ns, "System.Collections.Generic") == 0 && std::strcmp(name, "List`1") == 0) {
        if (out_elem_sig) {
            *out_elem_sig = gcls->class_inst->generic_args[0];
        }
        return true;
    }
    return false;
}

void classify_type_sig(LeanClrImpl* impl, const leanclr::metadata::RtTypeSig* ts,
                       proscenia_field_kind_t& out_kind, uint32_t& out_scalar_size,
                       proscenia_vm_class_t& out_class) {
    out_kind = PROSCENIA_FIELD_UNSUPPORTED;
    out_scalar_size = 0;
    out_class = PROSCENIA_VM_HANDLE_NULL;
    if (!ts) return;

    using ET = leanclr::metadata::RtElementType;
    switch (ts->ele_type) {
        case ET::Boolean: out_kind = PROSCENIA_FIELD_BOOL; out_scalar_size = 1; return;
        case ET::I1: out_kind = PROSCENIA_FIELD_I8; out_scalar_size = 1; return;
        case ET::U1: out_kind = PROSCENIA_FIELD_U8; out_scalar_size = 1; return;
        case ET::I2: out_kind = PROSCENIA_FIELD_I16; out_scalar_size = 2; return;
        case ET::U2: out_kind = PROSCENIA_FIELD_U16; out_scalar_size = 2; return;
        case ET::Char: out_kind = PROSCENIA_FIELD_CHAR; out_scalar_size = 2; return;
        case ET::I4: out_kind = PROSCENIA_FIELD_I32; out_scalar_size = 4; return;
        case ET::U4: out_kind = PROSCENIA_FIELD_U32; out_scalar_size = 4; return;
        case ET::I8: out_kind = PROSCENIA_FIELD_I64; out_scalar_size = 8; return;
        case ET::U8: out_kind = PROSCENIA_FIELD_U64; out_scalar_size = 8; return;
        case ET::R4: out_kind = PROSCENIA_FIELD_F32; out_scalar_size = 4; return;
        case ET::R8: out_kind = PROSCENIA_FIELD_F64; out_scalar_size = 8; return;
        case ET::String: out_kind = PROSCENIA_FIELD_STRING; return;
        default: break;
    }

    auto klass_r = leanclr::vm::Class::get_class_from_typesig(ts);
    if (klass_r.is_err() || !klass_r.unwrap()) return;
    auto* klass = klass_r.unwrap();
    (void)leanclr::vm::Class::initialize_super_types(klass).is_ok();

    if (leanclr::vm::Class::is_enum_type(klass)) {
        const auto et = leanclr::vm::Class::get_element_type(klass->element_class);
        switch (et) {
            case ET::I1: out_kind = PROSCENIA_FIELD_I8; out_scalar_size = 1; break;
            case ET::U1: out_kind = PROSCENIA_FIELD_U8; out_scalar_size = 1; break;
            case ET::I2: out_kind = PROSCENIA_FIELD_I16; out_scalar_size = 2; break;
            case ET::U2: out_kind = PROSCENIA_FIELD_U16; out_scalar_size = 2; break;
            case ET::I4: out_kind = PROSCENIA_FIELD_I32; out_scalar_size = 4; break;
            case ET::U4: out_kind = PROSCENIA_FIELD_U32; out_scalar_size = 4; break;
            case ET::I8: out_kind = PROSCENIA_FIELD_I64; out_scalar_size = 8; break;
            case ET::U8: out_kind = PROSCENIA_FIELD_U64; out_scalar_size = 8; break;
            default: out_kind = PROSCENIA_FIELD_I32; out_scalar_size = 4; break;
        }
        out_class = intern_class_handle(impl, klass);
        return;
    }

    if (impl->cls_unity_object &&
        leanclr::vm::Class::is_assignable_from(klass, impl->cls_unity_object)) {
        out_kind = PROSCENIA_FIELD_UNITY_OBJECT;
        out_class = intern_class_handle(impl, klass);
        return;
    }

    if (is_builtin_unity_struct(klass)) {
        out_kind = PROSCENIA_FIELD_SERIALIZABLE_VALUE;
        out_class = intern_class_handle(impl, klass);
        return;
    }

    if (klass->namespaze && klass->name &&
        std::strcmp(klass->namespaze, "UnityEngine") == 0 &&
        (std::strcmp(klass->name, "AnimationCurve") == 0 ||
         std::strcmp(klass->name, "Gradient") == 0)) {
        out_kind = PROSCENIA_FIELD_SERIALIZABLE_CLASS;
        out_class = intern_class_handle(impl, klass);
        return;
    }

    const uint32_t ser_flag = static_cast<uint32_t>(leanclr::metadata::RtTypeAttribute::Serializable);
    if ((klass->flags & ser_flag) != 0u) {
        const char* ns = klass->namespaze ? klass->namespaze : "";
        if (std::strcmp(ns, "System") == 0 || std::strncmp(ns, "System.", 7) == 0) {
            return;
        }
        out_kind = leanclr::vm::Class::is_value_type(klass) ? PROSCENIA_FIELD_SERIALIZABLE_VALUE
                                                            : PROSCENIA_FIELD_SERIALIZABLE_CLASS;
        out_class = intern_class_handle(impl, klass);
    }
}

proscenia_script_status_t lc_get_object_class(proscenia_script_host_t* host, proscenia_vm_object_t obj,
                                           proscenia_vm_class_t* out_class) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_class || obj == PROSCENIA_VM_HANDLE_NULL) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* rt_obj = reinterpret_cast<leanclr::vm::RtObject*>(static_cast<uintptr_t>(obj));
    if (!rt_obj || !rt_obj->klass) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    *out_class = intern_class_handle(impl, rt_obj->klass);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_get_serializable_fields(proscenia_script_host_t* host,
                                                  proscenia_vm_class_t klass_h,
                                                  proscenia_field_desc_t* out_fields,
                                                  size_t max_fields, size_t* out_count) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_count) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    *out_count = 0;
    auto it = impl->classes.find(klass_h);
    if (it == impl->classes.end() || !it->second) {
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    ensure_unity_meta_classes(impl);

    std::vector<leanclr::metadata::RtClass*> chain;
    for (auto* k = reinterpret_cast<leanclr::metadata::RtClass*>(it->second);
         k && !is_unity_serialization_base_stop(k);
         k = const_cast<leanclr::metadata::RtClass*>(k->parent)) {
        (void)leanclr::vm::Class::initialize_fields(k).is_ok();
        chain.push_back(k);
    }

    size_t written = 0;
    for (auto rit = chain.rbegin(); rit != chain.rend(); ++rit) {
        auto* k = *rit;
        for (uint16_t i = 0; i < k->field_count; ++i) {
            const auto* f = &k->fields[i];
            if (!f->name || !f->type_sig) continue;
            using FA = leanclr::metadata::RtFieldAttribute;
            const uint32_t fl = f->flags;
            if ((fl & static_cast<uint32_t>(FA::Static)) != 0u ||
                (fl & static_cast<uint32_t>(FA::InitOnly)) != 0u ||
                (fl & static_cast<uint32_t>(FA::Literal)) != 0u ||
                (fl & static_cast<uint32_t>(FA::NotSerialized)) != 0u) {
                continue;
            }
            const bool is_public =
                (fl & static_cast<uint32_t>(FA::FieldAccessMask)) ==
                static_cast<uint32_t>(FA::Public);
            bool has_ser_field = false;
            bool has_ser_ref = false;
            if (k->image && f->token != 0u) {
                if (impl->cls_serialize_field) {
                    auto r = leanclr::vm::CustomAttribute::has_customattribute_on_target(
                        k->image, f->token, impl->cls_serialize_field);
                    if (r.is_ok()) has_ser_field = r.unwrap();
                }
                if (impl->cls_serialize_ref) {
                    auto r = leanclr::vm::CustomAttribute::has_customattribute_on_target(
                        k->image, f->token, impl->cls_serialize_ref);
                    if (r.is_ok()) has_ser_ref = r.unwrap();
                }
            }
            // Built-in Unity sequential structs (e.g. Rect, LayerMask, Vector2Int, Bounds,
            // BoundsInt) serialize their private backing fields directly without [SerializeField].
            // RectOffset is intentionally excluded: its managed backing field is private IntPtr
            // m_Ptr and Unity serializes it as 4 int32s via bridge_materialize's RectOffset path.
            const bool is_builtin_fields =
                k->namespaze && std::strcmp(k->namespaze, "UnityEngine") == 0 && k->name &&
                (std::strcmp(k->name, "Rect") == 0 || std::strcmp(k->name, "RectInt") == 0 ||
                 std::strcmp(k->name, "Vector2Int") == 0 || std::strcmp(k->name, "Vector3Int") == 0 ||
                 std::strcmp(k->name, "LayerMask") == 0 || std::strcmp(k->name, "Bounds") == 0 ||
                 std::strcmp(k->name, "BoundsInt") == 0);
            if (!is_builtin_fields && !is_public && !has_ser_field && !has_ser_ref) {
                continue;
            }

            proscenia_field_desc_t desc{};
            desc.name = f->name;
            desc.field_id = intern_field_id(impl, f);
            desc.is_serialize_reference = has_ser_ref ? 1u : 0u;

            if (has_ser_ref) {
                auto set_ser_ref_target = [&](const leanclr::metadata::RtTypeSig* ts,
                                              proscenia_field_kind_t& out_k,
                                              proscenia_vm_class_t& out_c) {
                    out_k = PROSCENIA_FIELD_SERIALIZABLE_CLASS;
                    if (ts) {
                        auto kr = leanclr::vm::Class::get_class_from_typesig(ts);
                        if (kr.is_ok() && kr.unwrap()) {
                            out_c = intern_class_handle(impl, kr.unwrap());
                        }
                    }
                };
                if (f->type_sig->ele_type == leanclr::metadata::RtElementType::SZArray &&
                    f->type_sig->data.element_type) {
                    desc.kind = PROSCENIA_FIELD_ARRAY;
                    set_ser_ref_target(f->type_sig->data.element_type, desc.elem_kind,
                                       desc.value_class);
                } else {
                    const leanclr::metadata::RtTypeSig* list_elem = nullptr;
                    auto fcls_r = leanclr::vm::Class::get_class_from_typesig(f->type_sig);
                    if (fcls_r.is_ok() && fcls_r.unwrap() &&
                        is_list_generic_inst(fcls_r.unwrap(), &list_elem)) {
                        desc.kind = PROSCENIA_FIELD_LIST;
                        set_ser_ref_target(list_elem, desc.elem_kind, desc.value_class);
                    } else {
                        set_ser_ref_target(f->type_sig, desc.kind, desc.value_class);
                    }
                }
            } else if (f->type_sig->ele_type == leanclr::metadata::RtElementType::SZArray &&
                       f->type_sig->data.element_type) {
                auto ecls_r =
                    leanclr::vm::Class::get_class_from_typesig(f->type_sig->data.element_type);
                if (ecls_r.is_ok() && ecls_r.unwrap() &&
                    leanclr::vm::Class::is_interface(ecls_r.unwrap())) {
                    // Unity does not serialize interface fields without [SerializeReference].
                    continue;
                }
                desc.kind = PROSCENIA_FIELD_ARRAY;
                classify_type_sig(impl, f->type_sig->data.element_type, desc.elem_kind,
                                  desc.scalar_size, desc.value_class);
                if (desc.elem_kind == PROSCENIA_FIELD_UNSUPPORTED && ecls_r.is_ok() &&
                    ecls_r.unwrap()) {
                    auto* ecls = ecls_r.unwrap();
                    const uint32_t ser_flag =
                        static_cast<uint32_t>(leanclr::metadata::RtTypeAttribute::Serializable);
                    const char* ns = ecls->namespaze ? ecls->namespaze : "";
                    const bool is_non_list_sys_col =
                        std::strcmp(ns, "System.Collections.Generic") == 0 ||
                        std::strcmp(ns, "System.Collections") == 0;
                    if ((ecls->flags & ser_flag) == 0u || is_non_list_sys_col) {
                        continue;
                    }
                }
            } else {
                const leanclr::metadata::RtTypeSig* list_elem = nullptr;
                auto fcls_r = leanclr::vm::Class::get_class_from_typesig(f->type_sig);
                if (fcls_r.is_ok() && fcls_r.unwrap()) {
                    auto* fcls = fcls_r.unwrap();
                    if (leanclr::vm::Class::is_interface(fcls)) {
                        // Unity does not serialize interface fields without [SerializeReference].
                        continue;
                    }
                    // Unity does not serialize Delegate / MulticastDelegate fields.
                    bool is_delegate = false;
                    for (auto* p = fcls; p; p = const_cast<leanclr::metadata::RtClass*>(p->parent)) {
                        if (p->namespaze && std::strcmp(p->namespaze, "System") == 0 && p->name &&
                            (std::strcmp(p->name, "Delegate") == 0 ||
                             std::strcmp(p->name, "MulticastDelegate") == 0)) {
                            is_delegate = true;
                            break;
                        }
                    }
                    if (is_delegate) continue;
                }
                if (fcls_r.is_ok() && fcls_r.unwrap() &&
                    is_list_generic_inst(fcls_r.unwrap(), &list_elem)) {
                    auto lecls_r = leanclr::vm::Class::get_class_from_typesig(list_elem);
                    if (lecls_r.is_ok() && lecls_r.unwrap() &&
                        leanclr::vm::Class::is_interface(lecls_r.unwrap())) {
                        continue;
                    }
                    desc.kind = PROSCENIA_FIELD_LIST;
                    classify_type_sig(impl, list_elem, desc.elem_kind, desc.scalar_size,
                                      desc.value_class);
                    if (desc.elem_kind == PROSCENIA_FIELD_UNSUPPORTED && lecls_r.is_ok() &&
                        lecls_r.unwrap()) {
                        auto* lecls = lecls_r.unwrap();
                        const uint32_t ser_flag = static_cast<uint32_t>(
                            leanclr::metadata::RtTypeAttribute::Serializable);
                        const char* ns = lecls->namespaze ? lecls->namespaze : "";
                        const bool is_non_list_sys_col =
                            std::strcmp(ns, "System.Collections.Generic") == 0 ||
                            std::strcmp(ns, "System.Collections") == 0;
                        if ((lecls->flags & ser_flag) == 0u || is_non_list_sys_col) {
                            continue;
                        }
                    }
                } else {
                    classify_type_sig(impl, f->type_sig, desc.kind, desc.scalar_size,
                                      desc.value_class);
                    if (desc.kind == PROSCENIA_FIELD_UNSUPPORTED && fcls_r.is_ok() && fcls_r.unwrap()) {
                        auto* fcls = fcls_r.unwrap();
                        const uint32_t ser_flag =
                            static_cast<uint32_t>(leanclr::metadata::RtTypeAttribute::Serializable);
                        const char* ns = fcls->namespaze ? fcls->namespaze : "";
                        const bool is_non_list_sys_col =
                            std::strcmp(ns, "System.Collections.Generic") == 0 ||
                            std::strcmp(ns, "System.Collections") == 0;
                        // Unity does not serialize non-[Serializable] classes/structs (except
                        // UnityEngine.Object / built-in structs / AnimationCurve handled above)
                        // nor non-List System.Collections types (Stack<T>, Queue<T>, Dictionary).
                        if ((fcls->flags & ser_flag) == 0u || is_non_list_sys_col) {
                            continue;
                        }
                    }
                }
            }

            if (out_fields && written < max_fields) {
                out_fields[written] = desc;
            }
            ++written;
        }
    }
    *out_count = written;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_set_field_data(proscenia_script_host_t* host, proscenia_vm_object_t obj,
                                         uint32_t field_id, proscenia_field_kind_t kind,
                                         const void* data_ptr, size_t data_size) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || field_id == 0 ||
        field_id > impl->field_defs.size()) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const auto* field = impl->field_defs[field_id - 1u];
    auto* rt_obj = reinterpret_cast<leanclr::vm::RtObject*>(static_cast<uintptr_t>(obj));
    if (!field || !rt_obj) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;

    switch (kind) {
        case PROSCENIA_FIELD_STRING: {
            leanclr::vm::RtString* s = nullptr;
            if (data_ptr) {
                const auto* uv = static_cast<const proscenia_utf8_view_t*>(data_ptr);
                s = uv->data ? leanclr::vm::String::create_string_from_utf8chars(
                                   uv->data, static_cast<int32_t>(uv->length))
                             : leanclr::vm::String::create_string_from_utf8chars("", 0);
            }
            void* p = s;
            return leanclr::vm::Field::set_instance_value(field, rt_obj, &p).is_ok()
                       ? PROSCENIA_SCRIPT_OK
                       : PROSCENIA_SCRIPT_ERR_INTERNAL;
        }
        case PROSCENIA_FIELD_UNITY_OBJECT:
        case PROSCENIA_FIELD_SERIALIZABLE_CLASS: {
            proscenia_vm_object_t val_obj = PROSCENIA_VM_HANDLE_NULL;
            if (data_ptr && data_size >= sizeof(proscenia_vm_object_t)) {
                std::memcpy(&val_obj, data_ptr, sizeof(val_obj));
            }
            void* p = reinterpret_cast<void*>(static_cast<uintptr_t>(val_obj));
            return leanclr::vm::Field::set_instance_value(field, rt_obj, &p).is_ok()
                       ? PROSCENIA_SCRIPT_OK
                       : PROSCENIA_SCRIPT_ERR_INTERNAL;
        }
        case PROSCENIA_FIELD_SERIALIZABLE_VALUE: {
            proscenia_vm_object_t boxed = PROSCENIA_VM_HANDLE_NULL;
            if (data_ptr && data_size >= sizeof(proscenia_vm_object_t)) {
                std::memcpy(&boxed, data_ptr, sizeof(boxed));
            }
            if (boxed == PROSCENIA_VM_HANDLE_NULL) return PROSCENIA_SCRIPT_OK;
            auto fcls_r = leanclr::vm::Class::get_class_from_typesig(field->type_sig);
            if (fcls_r.is_err() || !fcls_r.unwrap()) return PROSCENIA_SCRIPT_ERR_INTERNAL;
            auto unbox_r = leanclr::vm::Object::unbox_ex(
                reinterpret_cast<leanclr::vm::RtObject*>(static_cast<uintptr_t>(boxed)),
                fcls_r.unwrap());
            if (unbox_r.is_err() || !unbox_r.unwrap()) return PROSCENIA_SCRIPT_ERR_INTERNAL;
            return leanclr::vm::Field::set_instance_value(field, rt_obj, unbox_r.unwrap()).is_ok()
                       ? PROSCENIA_SCRIPT_OK
                       : PROSCENIA_SCRIPT_ERR_INTERNAL;
        }
        default: {
            if (!data_ptr || data_size == 0) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
            return leanclr::vm::Field::set_instance_value(field, rt_obj, data_ptr).is_ok()
                       ? PROSCENIA_SCRIPT_OK
                       : PROSCENIA_SCRIPT_ERR_INTERNAL;
        }
    }
}

proscenia_script_status_t lc_set_field_list_or_array(proscenia_script_host_t* host, proscenia_vm_object_t obj,
                                                  uint32_t field_id,
                                                  proscenia_field_kind_t container_kind,
                                                  proscenia_vm_class_t elem_class_h,
                                                  proscenia_field_kind_t elem_kind,
                                                  const proscenia_value_t* elements,
                                                  size_t element_count) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || field_id == 0 ||
        field_id > impl->field_defs.size()) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const auto* field = impl->field_defs[field_id - 1u];
    auto* rt_obj = reinterpret_cast<leanclr::vm::RtObject*>(static_cast<uintptr_t>(obj));
    if (!field || !rt_obj) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;

    const auto& cor = leanclr::vm::Class::get_corlib_types();
    leanclr::metadata::RtClass* elem_klass = nullptr;
    if (auto it = impl->classes.find(elem_class_h); it != impl->classes.end()) {
        elem_klass = reinterpret_cast<leanclr::metadata::RtClass*>(it->second);
    } else {
        switch (elem_kind) {
            case PROSCENIA_FIELD_BOOL: elem_klass = cor.cls_boolean; break;
            case PROSCENIA_FIELD_I8: elem_klass = cor.cls_sbyte; break;
            case PROSCENIA_FIELD_U8: elem_klass = cor.cls_byte; break;
            case PROSCENIA_FIELD_I16: elem_klass = cor.cls_int16; break;
            case PROSCENIA_FIELD_U16: elem_klass = cor.cls_uint16; break;
            case PROSCENIA_FIELD_CHAR: elem_klass = cor.cls_char; break;
            case PROSCENIA_FIELD_I32: elem_klass = cor.cls_int32; break;
            case PROSCENIA_FIELD_U32: elem_klass = cor.cls_uint32; break;
            case PROSCENIA_FIELD_I64: elem_klass = cor.cls_int64; break;
            case PROSCENIA_FIELD_U64: elem_klass = cor.cls_uint64; break;
            case PROSCENIA_FIELD_F32: elem_klass = cor.cls_single; break;
            case PROSCENIA_FIELD_F64: elem_klass = cor.cls_double; break;
            case PROSCENIA_FIELD_STRING: elem_klass = cor.cls_string; break;
            default: break;
        }
    }
    if (!elem_klass) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;

    auto arr_r = LEANCLR_NEW_SZARRAY_FROM_ELE_KLASS_INTERNAL(
        elem_klass, static_cast<int32_t>(element_count), "lc_set_field_list_or_array");
    if (arr_r.is_err() || !arr_r.unwrap()) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    auto* arr = arr_r.unwrap();
    const size_t elem_size = leanclr::vm::Array::get_array_element_size(arr);
    auto* base = leanclr::vm::Array::get_array_data_start_as<uint8_t>(arr);

    for (size_t i = 0; i < element_count; ++i) {
        const auto& v = elements[i];
        uint8_t* dst = base + i * elem_size;
        if (elem_kind == PROSCENIA_FIELD_STRING) {
            auto* s = (v.kind == PROSCENIA_VAL_UTF8_VIEW && v.as.utf8.data)
                          ? leanclr::vm::String::create_string_from_utf8chars(
                                v.as.utf8.data, static_cast<int32_t>(v.as.utf8.length))
                          : leanclr::vm::String::create_string_from_utf8chars("", 0);
            void* p = s;
            std::memcpy(dst, &p, sizeof(p));
        } else if (elem_kind == PROSCENIA_FIELD_UNITY_OBJECT ||
                   elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
            void* p = (v.kind == PROSCENIA_VAL_OBJECT)
                          ? reinterpret_cast<void*>(static_cast<uintptr_t>(v.as.obj))
                          : nullptr;
            std::memcpy(dst, &p, sizeof(p));
        } else if (elem_kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE) {
            if (v.kind == PROSCENIA_VAL_OBJECT && v.as.obj != PROSCENIA_VM_HANDLE_NULL) {
                auto unbox_r = leanclr::vm::Object::unbox_ex(
                    reinterpret_cast<leanclr::vm::RtObject*>(static_cast<uintptr_t>(v.as.obj)),
                    elem_klass);
                if (unbox_r.is_ok() && unbox_r.unwrap()) {
                    std::memcpy(dst, unbox_r.unwrap(), elem_size);
                }
            }
        } else {
            uint64_t raw = v.as.u64;
            std::memcpy(dst, &raw, elem_size <= sizeof(raw) ? elem_size : sizeof(raw));
        }
    }

    if (container_kind == PROSCENIA_FIELD_ARRAY) {
        void* p = arr;
        return leanclr::vm::Field::set_instance_value(field, rt_obj, &p).is_ok()
                   ? PROSCENIA_SCRIPT_OK
                   : PROSCENIA_SCRIPT_ERR_INTERNAL;
    }

    // List<T>: allocate instance and populate Mono BCL _items / _size / _version fields.
    auto list_cls_r = leanclr::vm::Class::get_class_from_typesig(field->type_sig);
    if (list_cls_r.is_err() || !list_cls_r.unwrap()) return PROSCENIA_SCRIPT_ERR_INTERNAL;
    auto* list_cls = list_cls_r.unwrap();
    (void)leanclr::vm::Class::initialize_fields(list_cls).is_ok();
    auto list_obj_r = LEANCLR_NEWOBJ_INTERNAL(list_cls, "lc_set_field_list");
    if (list_obj_r.is_err() || !list_obj_r.unwrap()) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    auto* list_obj = list_obj_r.unwrap();
    if (const auto* f_items = leanclr::vm::Class::get_field_for_name(list_cls, "_items", false)) {
        void* ap = arr;
        (void)leanclr::vm::Field::set_instance_value(f_items, list_obj, &ap).is_ok();
    }
    if (const auto* f_size = leanclr::vm::Class::get_field_for_name(list_cls, "_size", false)) {
        int32_t sz = static_cast<int32_t>(element_count);
        (void)leanclr::vm::Field::set_instance_value(f_size, list_obj, &sz).is_ok();
    }
    if (const auto* f_ver = leanclr::vm::Class::get_field_for_name(list_cls, "_version", false)) {
        int32_t ver = 0;
        (void)leanclr::vm::Field::set_instance_value(f_ver, list_obj, &ver).is_ok();
    }
    void* lp = list_obj;
    return leanclr::vm::Field::set_instance_value(field, rt_obj, &lp).is_ok()
               ? PROSCENIA_SCRIPT_OK
               : PROSCENIA_SCRIPT_ERR_INTERNAL;
}

proscenia_script_status_t lc_create_object_array(proscenia_script_host_t* host,
                                              proscenia_vm_class_t elem_class_h,
                                              const proscenia_vm_object_t* items, size_t count,
                                              proscenia_vm_object_t* out_array,
                                              proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_array) {
        set_err(out_err, "invalid arguments to leanclr create_object_array");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    leanclr::metadata::RtClass* elem_klass = leanclr::vm::Class::get_corlib_types().cls_object;
    if (elem_class_h != PROSCENIA_VM_HANDLE_NULL) {
        auto it = impl->classes.find(elem_class_h);
        if (it == impl->classes.end() || !it->second) {
            set_err(out_err, "element class handle not found");
            return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        }
        elem_klass = reinterpret_cast<leanclr::metadata::RtClass*>(it->second);
    }
    auto arr_r = LEANCLR_NEW_SZARRAY_FROM_ELE_KLASS_INTERNAL(
        elem_klass, static_cast<int32_t>(count), "lc_create_object_array");
    if (arr_r.is_err() || !arr_r.unwrap()) {
        set_err(out_err, "leanclr object[] allocation failed");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    auto* arr = arr_r.unwrap();
    if (items) {
        for (size_t i = 0; i < count; ++i) {
            auto* p = reinterpret_cast<leanclr::vm::RtObject*>(static_cast<uintptr_t>(items[i]));
            leanclr::vm::Array::set_array_data_at<leanclr::vm::RtObject*>(
                arr, static_cast<int32_t>(i), p);
        }
    }
    *out_array = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(arr));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_create_object_array_from_type(proscenia_script_host_t* host,
                                                        proscenia_vm_object_t system_type_obj,
                                                        const proscenia_vm_object_t* items,
                                                        size_t count,
                                                        proscenia_vm_object_t* out_array,
                                                        proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_array) {
        set_err(out_err, "invalid arguments to leanclr create_object_array_from_type");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    leanclr::metadata::RtClass* elem_klass = leanclr::vm::Class::get_corlib_types().cls_object;
    if (system_type_obj != PROSCENIA_VM_HANDLE_NULL) {
        auto* rt_type = reinterpret_cast<leanclr::vm::RtReflectionType*>(
            static_cast<uintptr_t>(system_type_obj));
        if (rt_type && rt_type->type_handle) {
            auto klass_r = leanclr::vm::Class::get_class_from_typesig(rt_type->type_handle);
            if (klass_r.is_ok() && klass_r.unwrap()) {
                elem_klass = const_cast<leanclr::metadata::RtClass*>(klass_r.unwrap());
            }
        }
    }
    auto arr_r = LEANCLR_NEW_SZARRAY_FROM_ELE_KLASS_INTERNAL(
        elem_klass, static_cast<int32_t>(count), "lc_create_object_array_from_type");
    if (arr_r.is_err() || !arr_r.unwrap()) {
        set_err(out_err, "leanclr typed object[] allocation failed");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    auto* arr = arr_r.unwrap();
    if (items) {
        for (size_t i = 0; i < count; ++i) {
            auto* p = reinterpret_cast<leanclr::vm::RtObject*>(static_cast<uintptr_t>(items[i]));
            leanclr::vm::Array::set_array_data_at<leanclr::vm::RtObject*>(
                arr, static_cast<int32_t>(i), p);
        }
    }
    *out_array = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(arr));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_get_field_data(proscenia_script_host_t* host,
                                            proscenia_vm_object_t obj, uint32_t field_id,
                                            proscenia_field_kind_t kind, void* out_buf,
                                            size_t buf_size, size_t* out_size) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || field_id == 0u ||
        field_id > impl->field_defs.size() || !out_buf) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const auto* field = impl->field_defs[field_id - 1u];
    auto* rt_obj = reinterpret_cast<leanclr::vm::RtObject*>(static_cast<uintptr_t>(obj));
    if (!field || !rt_obj) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;

    if (kind == PROSCENIA_FIELD_STRING || kind == PROSCENIA_FIELD_UNITY_OBJECT ||
        kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS || kind == PROSCENIA_FIELD_ARRAY ||
        kind == PROSCENIA_FIELD_LIST) {
        if (buf_size < sizeof(proscenia_vm_object_t)) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
        void* p = nullptr;
        if (!leanclr::vm::Field::get_instance_value(field, rt_obj, &p).is_ok()) {
            return PROSCENIA_SCRIPT_ERR_INTERNAL;
        }
        const proscenia_vm_object_t hv =
            static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(p));
        std::memcpy(out_buf, &hv, sizeof(hv));
        if (out_size) *out_size = sizeof(hv);
        return PROSCENIA_SCRIPT_OK;
    }
    if (kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE) {
        if (buf_size < sizeof(proscenia_vm_object_t)) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
        auto fcls_r = leanclr::vm::Class::get_class_from_typesig(field->type_sig);
        if (fcls_r.is_err() || !fcls_r.unwrap()) return PROSCENIA_SCRIPT_ERR_INTERNAL;
        auto obj_r = LEANCLR_NEWOBJ_INTERNAL(fcls_r.unwrap(), "lc_get_field_data");
        if (obj_r.is_err() || !obj_r.unwrap()) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
        auto unbox_r = leanclr::vm::Object::unbox_ex(obj_r.unwrap(), fcls_r.unwrap());
        if (unbox_r.is_err() || !unbox_r.unwrap()) return PROSCENIA_SCRIPT_ERR_INTERNAL;
        if (!leanclr::vm::Field::get_instance_value(field, rt_obj,
                                                    const_cast<void*>(unbox_r.unwrap()))
                 .is_ok()) {
            return PROSCENIA_SCRIPT_ERR_INTERNAL;
        }
        const proscenia_vm_object_t hv =
            static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(obj_r.unwrap()));
        std::memcpy(out_buf, &hv, sizeof(hv));
        if (out_size) *out_size = sizeof(hv);
        return PROSCENIA_SCRIPT_OK;
    }
    auto fsz_r = leanclr::vm::Field::get_field_size(field);
    if (fsz_r.is_err()) return PROSCENIA_SCRIPT_ERR_INTERNAL;
    const size_t fsz = fsz_r.unwrap();
    if (buf_size < fsz) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    if (!leanclr::vm::Field::get_instance_value(field, rt_obj, out_buf).is_ok()) {
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    if (out_size) *out_size = fsz;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_read_string_utf8(proscenia_script_host_t* host,
                                              proscenia_vm_object_t string_obj, char* out_buf,
                                              size_t buf_size, size_t* out_len) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_len) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    if (string_obj == PROSCENIA_VM_HANDLE_NULL) {
        *out_len = 0u;
        return PROSCENIA_SCRIPT_OK;
    }
    auto* s = reinterpret_cast<leanclr::vm::RtString*>(static_cast<uintptr_t>(string_obj));
    const uint16_t* chars = leanclr::vm::String::get_chars_ptr(s);
    const int32_t len = leanclr::vm::String::get_length(s);
    std::string utf8;
    if (chars && len > 0) {
        utf8.reserve(static_cast<size_t>(len));
        for (int32_t i = 0; i < len; ++i) {
            uint32_t cp = chars[i];
            if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < len) {
                const uint32_t lo = chars[i + 1];
                if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                    cp = 0x10000u + (((cp - 0xD800u) << 10u) | (lo - 0xDC00u));
                    ++i;
                }
            }
            if (cp < 0x80u) {
                utf8.push_back(static_cast<char>(cp));
            } else if (cp < 0x800u) {
                utf8.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
                utf8.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            } else if (cp < 0x10000u) {
                utf8.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
                utf8.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
                utf8.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            } else {
                utf8.push_back(static_cast<char>(0xF0u | (cp >> 18u)));
                utf8.push_back(static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
                utf8.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
                utf8.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
        }
    }
    *out_len = utf8.size();
    if (out_buf && buf_size > 0u && !utf8.empty()) {
        std::memcpy(out_buf, utf8.data(), std::min(buf_size, utf8.size()));
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t lc_box_value_bytes(proscenia_script_host_t* host,
                                             proscenia_vm_class_t value_class,
                                             const void* data_ptr, size_t data_size,
                                             proscenia_vm_object_t* out_object) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || value_class == PROSCENIA_VM_HANDLE_NULL || !data_ptr ||
        data_size == 0u || !out_object) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->classes.find(value_class);
    if (it == impl->classes.end()) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    auto* rt_klass = reinterpret_cast<const leanclr::metadata::RtClass*>(it->second);
    auto obj_r = LEANCLR_NEWOBJ_INTERNAL(rt_klass, "lc_box_value_bytes");
    if (obj_r.is_err() || !obj_r.unwrap()) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    auto unbox_r = leanclr::vm::Object::unbox_ex(obj_r.unwrap(), rt_klass);
    if (unbox_r.is_err() || !unbox_r.unwrap()) return PROSCENIA_SCRIPT_ERR_INTERNAL;
    std::memcpy(const_cast<void*>(unbox_r.unwrap()), data_ptr, data_size);
    *out_object = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(obj_r.unwrap()));
    return PROSCENIA_SCRIPT_OK;
}

const uint32_t kLeanClrCaps = PROSCENIA_SCRIPT_CAP_CIL_ASSEMBLIES | PROSCENIA_SCRIPT_CAP_NO_JIT |
                              PROSCENIA_SCRIPT_CAP_MULTITHREAD | PROSCENIA_SCRIPT_CAP_REFLECTION |
                              PROSCENIA_SCRIPT_CAP_PINVOKE | PROSCENIA_SCRIPT_CAP_GC_HANDLES;

const proscenia_script_host_vtable_t kLeanClrVtable = {
    static_cast<uint32_t>(sizeof(proscenia_script_host_vtable_t)),
    PROSCENIA_SCRIPT_ABI_VERSION,
    "leanclr-mono-full",
    kLeanClrCaps,
    lc_destroy,
    lc_init,
    lc_shutdown,
    lc_register_icall,
    lc_invoke_icall,
    lc_load_assembly_bytes,
    lc_load_assembly_file,
    lc_find_class,
    lc_find_method,
    lc_create_object,
    lc_retain_handle,
    lc_release_handle,
    lc_resolve_handle,
    lc_invoke_method,
    lc_collect_garbage,
    lc_get_stats,
    lc_attach_thread,
    lc_detach_thread,
    lc_set_field_ptr,
    lc_get_field_ptr,
    lc_create_byte_array,
    lc_create_object_from_type,
    lc_set_field_object,
    lc_create_string_array,
    lc_get_gc_handle_intptr,
    lc_is_instance_of_type,
    lc_get_object_class,
    lc_get_serializable_fields,
    lc_set_field_data,
    lc_set_field_list_or_array,
    lc_create_object_array,
    lc_create_object_array_from_type,
    lc_get_field_bytes,
    lc_get_array_data,
    lc_create_string,
    lc_create_float_array,
    lc_write_array_data,
    lc_get_field_data,
    lc_read_string_utf8,
    lc_box_value_bytes,
};

proscenia_script_status_t lc_create_host(proscenia_script_host_t** out_host,
                                      proscenia_error_buf_t* out_err) {
    if (!out_host) {
        set_err(out_err, "out_host is null");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* impl = new (std::nothrow) LeanClrImpl();
    auto* host = new (std::nothrow) proscenia_script_host_t{&kLeanClrVtable, impl};
    if (!impl || !host) {
        delete impl;
        delete host;
        set_err(out_err, "out of memory creating LeanCLR host");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    *out_host = host;
    return PROSCENIA_SCRIPT_OK;
}

const proscenia_script_backend_descriptor_t kLeanClrDescriptor = {
    static_cast<uint32_t>(sizeof(proscenia_script_backend_descriptor_t)),
    PROSCENIA_SCRIPT_ABI_VERSION,
    "leanclr-mono-full",
    kLeanClrCaps,
    lc_create_host,
};

} // namespace

extern "C" {

const proscenia_script_backend_descriptor_t* proscenia_leanclr_backend_descriptor(void) {
    return &kLeanClrDescriptor;
}

void proscenia_leanclr_set_log_callback(proscenia_leanclr_log_fn fn) {
    g_log_callback.store(fn, std::memory_order_release);
}

} // extern "C"
