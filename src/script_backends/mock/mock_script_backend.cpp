#include "mock_script_backend.h"

#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

struct IcallEntry {
    unitas_icall_fn fn = nullptr;
    void* user_data = nullptr;
};

struct MethodEntry {
    unitas_vm_class_t klass = UNITAS_VM_HANDLE_NULL;
    std::string name;
    uint32_t param_count = 0;
    unitas_mock_method_fn fn = nullptr;
    void* user_data = nullptr;
};

struct FieldEntry {
    uint32_t field_id = 0;
    std::string name;
    unitas_field_kind_t kind = UNITAS_FIELD_UNSUPPORTED;
    unitas_field_kind_t elem_kind = UNITAS_FIELD_UNSUPPORTED;
    uint32_t scalar_size = 0;
};

struct ClassEntry {
    unitas_vm_assembly_t assembly = UNITAS_VM_HANDLE_NULL;
    std::string ns;
    std::string name;
    std::vector<FieldEntry> fields;
};

struct ObjectEntry {
    unitas_vm_class_t klass = UNITAS_VM_HANDLE_NULL;
    bool alive = true;
    std::unordered_map<uint32_t, std::vector<uint8_t>> field_bytes;
    std::unordered_map<std::string, unitas_vm_object_t> ref_fields;
    std::unordered_map<uint32_t, size_t> field_list_counts;
    std::vector<unitas_vm_object_t> array_items;
    bool is_array = false;
};

struct HandleEntry {
    unitas_vm_object_t obj = UNITAS_VM_HANDLE_NULL;
    bool is_weak = false;
};

struct MockImpl {
    bool initialized = false;
    uint64_t next_id = 1;
    std::unordered_map<std::string, IcallEntry> icalls;
    std::unordered_map<unitas_vm_assembly_t, std::string> assemblies;
    std::unordered_map<unitas_vm_class_t, ClassEntry> classes;
    std::unordered_map<unitas_vm_method_t, MethodEntry> methods;
    std::unordered_map<unitas_vm_object_t, ObjectEntry> objects;
    std::unordered_map<unitas_vm_gc_handle_t, HandleEntry> handles;
    unitas_script_stats_t stats{};
};

void set_err(unitas_error_buf_t* out_err, const char* msg) noexcept {
    if (!out_err || !out_err->data || out_err->capacity == 0) {
        return;
    }
    std::snprintf(out_err->data, out_err->capacity, "%s", msg ? msg : "mock backend error");
}

MockImpl* get_impl(unitas_script_host_t* host) noexcept {
    return host ? static_cast<MockImpl*>(host->impl) : nullptr;
}

void mock_destroy(unitas_script_host_t* host) {
    if (!host) {
        return;
    }
    delete get_impl(host);
    delete host;
}

unitas_script_status_t mock_init(unitas_script_host_t* host,
                                 const unitas_script_host_config_t* config,
                                 unitas_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !config) {
        set_err(out_err, "invalid arguments to mock_init");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    if (config->abi_version != UNITAS_SCRIPT_ABI_VERSION ||
        config->struct_size < sizeof(unitas_script_host_config_t)) {
        set_err(out_err, "ABI mismatch in mock_init");
        return UNITAS_SCRIPT_ERR_ABI_MISMATCH;
    }
    impl->initialized = true;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t mock_shutdown(unitas_script_host_t* host) {
    auto* impl = get_impl(host);
    if (!impl) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    impl->handles.clear();
    impl->objects.clear();
    impl->methods.clear();
    impl->classes.clear();
    impl->assemblies.clear();
    impl->icalls.clear();
    impl->initialized = false;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t mock_register_icall(unitas_script_host_t* host, const char* signature_utf8,
                                           unitas_icall_fn fn, void* user_data) {
    auto* impl = get_impl(host);
    if (!impl || !signature_utf8 || !fn) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    impl->icalls[signature_utf8] = IcallEntry{fn, user_data};
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t mock_invoke_icall(unitas_script_host_t* host, const char* signature_utf8,
                                         uint32_t argc, const unitas_value_t* argv,
                                         unitas_value_t* out_result, unitas_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !signature_utf8) {
        set_err(out_err, "invalid arguments to mock_invoke_icall");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->icalls.find(signature_utf8);
    if (it == impl->icalls.end()) {
        set_err(out_err, "icall not registered");
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    ++impl->stats.icall_invokes;
    return it->second.fn(it->second.user_data, host, argc, argv, out_result, out_err);
}

unitas_script_status_t mock_load_assembly_bytes(unitas_script_host_t* host,
                                                const char* assembly_name_utf8,
                                                const uint8_t* /*bytes*/, size_t /*size*/,
                                                unitas_vm_assembly_t* out_assembly,
                                                unitas_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !assembly_name_utf8 || !out_assembly) {
        set_err(out_err, "invalid arguments to mock_load_assembly_bytes");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    const unitas_vm_assembly_t id = impl->next_id++;
    impl->assemblies.emplace(id, assembly_name_utf8);
    impl->stats.loaded_assemblies = impl->assemblies.size();
    *out_assembly = id;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t mock_load_assembly_file(unitas_script_host_t* host, const char* path_utf8,
                                               unitas_vm_assembly_t* out_assembly,
                                               unitas_error_buf_t* out_err) {
    return mock_load_assembly_bytes(host, path_utf8, nullptr, 0, out_assembly, out_err);
}

unitas_script_status_t mock_find_class(unitas_script_host_t* host, unitas_vm_assembly_t assembly,
                                       const char* namespace_utf8, const char* class_name_utf8,
                                       unitas_vm_class_t* out_class) {
    auto* impl = get_impl(host);
    if (!impl || !class_name_utf8 || !out_class) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    const char* ns = namespace_utf8 ? namespace_utf8 : "";
    for (const auto& [id, cls] : impl->classes) {
        if (cls.assembly == assembly && cls.ns == ns && cls.name == class_name_utf8) {
            *out_class = id;
            return UNITAS_SCRIPT_OK;
        }
    }
    return UNITAS_SCRIPT_ERR_NOT_FOUND;
}

unitas_script_status_t mock_find_method(unitas_script_host_t* host, unitas_vm_class_t klass,
                                        const char* method_name_utf8, uint32_t param_count,
                                        unitas_vm_method_t* out_method) {
    auto* impl = get_impl(host);
    if (!impl || !method_name_utf8 || !out_method) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    for (const auto& [id, m] : impl->methods) {
        if (m.klass == klass && m.name == method_name_utf8 && m.param_count == param_count) {
            *out_method = id;
            return UNITAS_SCRIPT_OK;
        }
    }
    return UNITAS_SCRIPT_ERR_NOT_FOUND;
}

unitas_script_status_t mock_create_object(unitas_script_host_t* host, unitas_vm_class_t klass,
                                          unitas_vm_object_t* out_object,
                                          unitas_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !out_object || impl->classes.find(klass) == impl->classes.end()) {
        set_err(out_err, "invalid class for mock_create_object");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    const unitas_vm_object_t id = impl->next_id++;
    impl->objects.emplace(id, ObjectEntry{klass, true, {}, {}, {}, {}, false});
    impl->stats.managed_heap_bytes += 64u;
    *out_object = id;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t mock_set_field_object(unitas_script_host_t* host, unitas_vm_object_t obj,
                                             const char* field_name_utf8,
                                             unitas_vm_object_t value_obj) {
    auto* impl = get_impl(host);
    if (!impl || !field_name_utf8) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->objects.find(obj);
    if (it == impl->objects.end()) {
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    it->second.ref_fields[field_name_utf8] = value_obj;
    // Mirror into field_list_counts when the assigned value is a mock array.
    if (auto ait = impl->objects.find(value_obj); ait != impl->objects.end() && ait->second.is_array) {
        if (auto cit = impl->classes.find(it->second.klass); cit != impl->classes.end()) {
            for (const auto& f : cit->second.fields) {
                if (f.name == field_name_utf8) {
                    it->second.field_list_counts[f.field_id] = ait->second.array_items.size();
                    break;
                }
            }
        }
    }
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t mock_create_string_array(unitas_script_host_t* host,
                                                const unitas_utf8_view_t* items, size_t count,
                                                unitas_vm_object_t* out_array,
                                                unitas_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !out_array) {
        set_err(out_err, "invalid arguments to mock_create_string_array");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    ObjectEntry entry{};
    entry.alive = true;
    entry.is_array = true;
    entry.array_items.resize(count, UNITAS_VM_HANDLE_NULL);
    (void)items;
    const unitas_vm_object_t id = impl->next_id++;
    impl->objects.emplace(id, std::move(entry));
    *out_array = id;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t mock_is_instance_of_type(unitas_script_host_t* host,
                                                unitas_vm_object_t obj,
                                                unitas_vm_object_t system_type_obj,
                                                int32_t* out_is_instance) {
    auto* impl = get_impl(host);
    if (!impl || !out_is_instance) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->objects.find(obj);
    if (it == impl->objects.end()) {
        *out_is_instance = 0;
        return UNITAS_SCRIPT_OK;
    }
    // In mock tests, system_type_obj encodes the target unitas_vm_class_t handle directly.
    *out_is_instance = (it->second.klass == static_cast<unitas_vm_class_t>(system_type_obj)) ? 1 : 0;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t mock_get_object_class(unitas_script_host_t* host, unitas_vm_object_t obj,
                                             unitas_vm_class_t* out_class) {
    auto* impl = get_impl(host);
    if (!impl || !out_class) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->objects.find(obj);
    if (it == impl->objects.end()) {
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    *out_class = it->second.klass;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t mock_get_serializable_fields(unitas_script_host_t* host,
                                                    unitas_vm_class_t klass,
                                                    unitas_field_desc_t* out_fields,
                                                    size_t max_fields, size_t* out_count) {
    auto* impl = get_impl(host);
    if (!impl || !out_count) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->classes.find(klass);
    if (it == impl->classes.end()) {
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    const auto& fs = it->second.fields;
    *out_count = fs.size();
    if (out_fields && max_fields > 0) {
        const size_t n = fs.size() < max_fields ? fs.size() : max_fields;
        for (size_t i = 0; i < n; ++i) {
            out_fields[i].name = fs[i].name.c_str();
            out_fields[i].field_id = fs[i].field_id;
            out_fields[i].is_serialize_reference = 0u;
            out_fields[i].kind = fs[i].kind;
            out_fields[i].elem_kind = fs[i].elem_kind;
            out_fields[i].scalar_size = fs[i].scalar_size;
            out_fields[i].value_class = UNITAS_VM_HANDLE_NULL;
        }
    }
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t mock_set_field_data(unitas_script_host_t* host, unitas_vm_object_t obj,
                                           uint32_t field_id, unitas_field_kind_t kind,
                                           const void* data_ptr, size_t data_size) {
    auto* impl = get_impl(host);
    if (!impl) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->objects.find(obj);
    if (it == impl->objects.end()) {
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    if (kind == UNITAS_FIELD_STRING && data_ptr && data_size == sizeof(unitas_utf8_view_t)) {
        const auto* uv = static_cast<const unitas_utf8_view_t*>(data_ptr);
        std::vector<uint8_t> buf(uv->length);
        if (uv->length > 0 && uv->data) {
            std::memcpy(buf.data(), uv->data, uv->length);
        }
        it->second.field_bytes[field_id] = std::move(buf);
        return UNITAS_SCRIPT_OK;
    }
    std::vector<uint8_t> buf(data_size);
    if (data_size > 0 && data_ptr) {
        std::memcpy(buf.data(), data_ptr, data_size);
    }
    it->second.field_bytes[field_id] = std::move(buf);
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t mock_set_field_list_or_array(
    unitas_script_host_t* host, unitas_vm_object_t obj, uint32_t field_id,
    unitas_field_kind_t /*container_kind*/, unitas_vm_class_t /*elem_class*/,
    unitas_field_kind_t /*elem_kind*/, const unitas_value_t* /*elements*/, size_t element_count) {
    auto* impl = get_impl(host);
    if (!impl) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->objects.find(obj);
    if (it == impl->objects.end()) {
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    it->second.field_list_counts[field_id] = element_count;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t mock_create_object_array(unitas_script_host_t* host,
                                                unitas_vm_class_t elem_class,
                                                const unitas_vm_object_t* items, size_t count,
                                                unitas_vm_object_t* out_array,
                                                unitas_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !out_array) {
        set_err(out_err, "invalid arguments to mock_create_object_array");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    ObjectEntry entry{};
    entry.klass = elem_class;
    entry.alive = true;
    entry.is_array = true;
    if (items && count > 0) {
        entry.array_items.assign(items, items + count);
    }
    const unitas_vm_object_t id = impl->next_id++;
    impl->objects.emplace(id, std::move(entry));
    *out_array = id;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t mock_retain_handle(unitas_script_host_t* host, unitas_vm_object_t obj,
                                          int32_t is_weak, unitas_vm_gc_handle_t* out_handle) {
    auto* impl = get_impl(host);
    if (!impl || !out_handle || impl->objects.find(obj) == impl->objects.end()) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    const unitas_vm_gc_handle_t id = impl->next_id++;
    impl->handles.emplace(id, HandleEntry{obj, is_weak != 0});
    *out_handle = id;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t mock_release_handle(unitas_script_host_t* host,
                                           unitas_vm_gc_handle_t handle) {
    auto* impl = get_impl(host);
    if (!impl) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    impl->handles.erase(handle);
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t mock_resolve_handle(unitas_script_host_t* host,
                                           unitas_vm_gc_handle_t handle,
                                           unitas_vm_object_t* out_obj) {
    auto* impl = get_impl(host);
    if (!impl || !out_obj) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->handles.find(handle);
    if (it == impl->handles.end()) {
        *out_obj = UNITAS_VM_HANDLE_NULL;
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    *out_obj = it->second.obj;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t mock_invoke_method(unitas_script_host_t* host, unitas_vm_method_t method,
                                          unitas_vm_object_t instance_or_null, uint32_t argc,
                                          const unitas_value_t* argv, unitas_value_t* out_result,
                                          unitas_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl) {
        set_err(out_err, "invalid host in mock_invoke_method");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->methods.find(method);
    if (it == impl->methods.end() || !it->second.fn) {
        set_err(out_err, "method not found in mock backend");
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    ++impl->stats.method_invokes;
    return it->second.fn(host, instance_or_null, argc, argv, out_result, it->second.user_data);
}

unitas_script_status_t mock_collect_garbage(unitas_script_host_t* host, int32_t /*full*/) {
    auto* impl = get_impl(host);
    if (!impl) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    ++impl->stats.gc_collections;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t mock_get_stats(unitas_script_host_t* host,
                                      unitas_script_stats_t* out_stats) {
    auto* impl = get_impl(host);
    if (!impl || !out_stats) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    *out_stats = impl->stats;
    return UNITAS_SCRIPT_OK;
}

const unitas_script_host_vtable_t kMockVtable = {
    static_cast<uint32_t>(sizeof(unitas_script_host_vtable_t)),
    UNITAS_SCRIPT_ABI_VERSION,
    "mock",
    UNITAS_SCRIPT_CAP_CIL_ASSEMBLIES | UNITAS_SCRIPT_CAP_NO_JIT | UNITAS_SCRIPT_CAP_GC_HANDLES,
    mock_destroy,
    mock_init,
    mock_shutdown,
    mock_register_icall,
    mock_invoke_icall,
    mock_load_assembly_bytes,
    mock_load_assembly_file,
    mock_find_class,
    mock_find_method,
    mock_create_object,
    mock_retain_handle,
    mock_release_handle,
    mock_resolve_handle,
    mock_invoke_method,
    mock_collect_garbage,
    mock_get_stats,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    mock_set_field_object,
    mock_create_string_array,
    nullptr,
    mock_is_instance_of_type,
    mock_get_object_class,
    mock_get_serializable_fields,
    mock_set_field_data,
    mock_set_field_list_or_array,
    mock_create_object_array,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
};

unitas_script_status_t mock_create_host(unitas_script_host_t** out_host,
                                        unitas_error_buf_t* out_err) {
    if (!out_host) {
        set_err(out_err, "out_host is null");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto* impl = new (std::nothrow) MockImpl();
    auto* host = new (std::nothrow) unitas_script_host_t{&kMockVtable, impl};
    if (!impl || !host) {
        delete impl;
        delete host;
        set_err(out_err, "out of memory creating mock host");
        return UNITAS_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    *out_host = host;
    return UNITAS_SCRIPT_OK;
}

const unitas_script_backend_descriptor_t kMockDescriptor = {
    static_cast<uint32_t>(sizeof(unitas_script_backend_descriptor_t)),
    UNITAS_SCRIPT_ABI_VERSION,
    "mock",
    UNITAS_SCRIPT_CAP_CIL_ASSEMBLIES | UNITAS_SCRIPT_CAP_NO_JIT | UNITAS_SCRIPT_CAP_GC_HANDLES,
    mock_create_host,
};

} // namespace

extern "C" {

const unitas_script_backend_descriptor_t* unitas_mock_backend_descriptor(void) {
    return &kMockDescriptor;
}

unitas_script_status_t unitas_mock_register_class(unitas_script_host_t* host,
                                                  unitas_vm_assembly_t assembly,
                                                  const char* namespace_utf8,
                                                  const char* class_name_utf8,
                                                  unitas_vm_class_t* out_class) {
    auto* impl = get_impl(host);
    if (!impl || !class_name_utf8 || !out_class) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    const unitas_vm_class_t id = impl->next_id++;
    impl->classes.emplace(
        id, ClassEntry{assembly, namespace_utf8 ? namespace_utf8 : "", class_name_utf8, {}});
    *out_class = id;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t unitas_mock_register_method(unitas_script_host_t* host,
                                                   unitas_vm_class_t klass,
                                                   const char* method_name_utf8,
                                                   uint32_t param_count,
                                                   unitas_mock_method_fn fn, void* user_data,
                                                   unitas_vm_method_t* out_method) {
    auto* impl = get_impl(host);
    if (!impl || !method_name_utf8 || !fn || !out_method) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    const unitas_vm_method_t id = impl->next_id++;
    impl->methods.emplace(id, MethodEntry{klass, method_name_utf8, param_count, fn, user_data});
    *out_method = id;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t unitas_mock_register_field(unitas_script_host_t* host,
                                                  unitas_vm_class_t klass,
                                                  const char* field_name_utf8,
                                                  unitas_field_kind_t kind,
                                                  unitas_field_kind_t elem_kind,
                                                  uint32_t scalar_size, uint32_t* out_field_id) {
    auto* impl = get_impl(host);
    if (!impl || !field_name_utf8 || !out_field_id) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->classes.find(klass);
    if (it == impl->classes.end()) {
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    const uint32_t fid = static_cast<uint32_t>(it->second.fields.size() + 1u);
    it->second.fields.push_back(FieldEntry{fid, field_name_utf8, kind, elem_kind, scalar_size});
    *out_field_id = fid;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t unitas_mock_get_field_bytes(unitas_script_host_t* host,
                                                   unitas_vm_object_t obj, uint32_t field_id,
                                                   void* out_buf, size_t buf_cap,
                                                   size_t* out_size) {
    auto* impl = get_impl(host);
    if (!impl || !out_size) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto oit = impl->objects.find(obj);
    if (oit == impl->objects.end()) {
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    auto fit = oit->second.field_bytes.find(field_id);
    if (fit == oit->second.field_bytes.end()) {
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    *out_size = fit->second.size();
    if (out_buf && buf_cap >= fit->second.size() && !fit->second.empty()) {
        std::memcpy(out_buf, fit->second.data(), fit->second.size());
    }
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t unitas_mock_get_field_list_count(unitas_script_host_t* host,
                                                        unitas_vm_object_t obj, uint32_t field_id,
                                                        size_t* out_count) {
    auto* impl = get_impl(host);
    if (!impl || !out_count) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto oit = impl->objects.find(obj);
    if (oit == impl->objects.end()) {
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    auto fit = oit->second.field_list_counts.find(field_id);
    if (fit == oit->second.field_list_counts.end()) {
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    *out_count = fit->second;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t unitas_mock_get_array_length(unitas_script_host_t* host,
                                                    unitas_vm_object_t arr_obj, size_t* out_count) {
    auto* impl = get_impl(host);
    if (!impl || !out_count) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto oit = impl->objects.find(arr_obj);
    if (oit == impl->objects.end() || !oit->second.is_array) {
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    *out_count = oit->second.array_items.size();
    return UNITAS_SCRIPT_OK;
}

} // extern "C"
