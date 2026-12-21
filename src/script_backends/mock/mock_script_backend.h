#ifndef UNITAS_MOCK_SCRIPT_BACKEND_H
#define UNITAS_MOCK_SCRIPT_BACKEND_H

#include "unitas/script_abi/unitas_script_host.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pure C-ABI mock scripting backend used for decoupled unit/integration tests.
 * Links ONLY unitas_script_abi (zero dependency on unitas_engine).
 */

typedef unitas_script_status_t (*unitas_mock_method_fn)(
    unitas_script_host_t *host,
    unitas_vm_object_t instance,
    uint32_t argc,
    const unitas_value_t *argv,
    unitas_value_t *out_result,
    void *user_data
);

const unitas_script_backend_descriptor_t *unitas_mock_backend_descriptor(void);

unitas_script_status_t unitas_mock_register_class(
    unitas_script_host_t *host,
    unitas_vm_assembly_t assembly,
    const char *namespace_utf8,
    const char *class_name_utf8,
    unitas_vm_class_t *out_class
);

unitas_script_status_t unitas_mock_register_method(
    unitas_script_host_t *host,
    unitas_vm_class_t klass,
    const char *method_name_utf8,
    uint32_t param_count,
    unitas_mock_method_fn fn,
    void *user_data,
    unitas_vm_method_t *out_method
);

unitas_script_status_t unitas_mock_register_field(
    unitas_script_host_t *host,
    unitas_vm_class_t klass,
    const char *field_name_utf8,
    unitas_field_kind_t kind,
    unitas_field_kind_t elem_kind,
    uint32_t scalar_size,
    uint32_t *out_field_id
);

unitas_script_status_t unitas_mock_get_field_bytes(
    unitas_script_host_t *host,
    unitas_vm_object_t obj,
    uint32_t field_id,
    void *out_buf,
    size_t buf_cap,
    size_t *out_size
);

unitas_script_status_t unitas_mock_get_field_list_count(
    unitas_script_host_t *host,
    unitas_vm_object_t obj,
    uint32_t field_id,
    size_t *out_count
);

unitas_script_status_t unitas_mock_get_array_length(
    unitas_script_host_t *host,
    unitas_vm_object_t arr_obj,
    size_t *out_count
);

#ifdef __cplusplus
}
#endif

#endif /* UNITAS_MOCK_SCRIPT_BACKEND_H */
