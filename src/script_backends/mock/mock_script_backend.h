#ifndef PROSCENIA_MOCK_SCRIPT_BACKEND_H
#define PROSCENIA_MOCK_SCRIPT_BACKEND_H

#include "proscenia/script_abi/proscenia_script_host.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pure C-ABI mock scripting backend used for decoupled unit/integration tests.
 * Links ONLY proscenia_script_abi (zero dependency on proscenia_engine).
 */

typedef proscenia_script_status_t (*proscenia_mock_method_fn)(
    proscenia_script_host_t *host,
    proscenia_vm_object_t instance,
    uint32_t argc,
    const proscenia_value_t *argv,
    proscenia_value_t *out_result,
    void *user_data
);

const proscenia_script_backend_descriptor_t *proscenia_mock_backend_descriptor(void);

proscenia_script_status_t proscenia_mock_register_class(
    proscenia_script_host_t *host,
    proscenia_vm_assembly_t assembly,
    const char *namespace_utf8,
    const char *class_name_utf8,
    proscenia_vm_class_t *out_class
);

proscenia_script_status_t proscenia_mock_register_method(
    proscenia_script_host_t *host,
    proscenia_vm_class_t klass,
    const char *method_name_utf8,
    uint32_t param_count,
    proscenia_mock_method_fn fn,
    void *user_data,
    proscenia_vm_method_t *out_method
);

proscenia_script_status_t proscenia_mock_register_field(
    proscenia_script_host_t *host,
    proscenia_vm_class_t klass,
    const char *field_name_utf8,
    proscenia_field_kind_t kind,
    proscenia_field_kind_t elem_kind,
    uint32_t scalar_size,
    uint32_t *out_field_id
);

proscenia_script_status_t proscenia_mock_get_field_bytes(
    proscenia_script_host_t *host,
    proscenia_vm_object_t obj,
    uint32_t field_id,
    void *out_buf,
    size_t buf_cap,
    size_t *out_size
);

proscenia_script_status_t proscenia_mock_get_field_list_count(
    proscenia_script_host_t *host,
    proscenia_vm_object_t obj,
    uint32_t field_id,
    size_t *out_count
);

proscenia_script_status_t proscenia_mock_get_array_length(
    proscenia_script_host_t *host,
    proscenia_vm_object_t arr_obj,
    size_t *out_count
);

#ifdef __cplusplus
}
#endif

#endif /* PROSCENIA_MOCK_SCRIPT_BACKEND_H */
