#ifndef PROSCENIA_SCRIPT_ABI_HOST_H
#define PROSCENIA_SCRIPT_ABI_HOST_H

/*
 * Pure C11 ABI contract between the Proscenia engine core and any swappable
 * scripting backend (LeanCLR, Mono Interpreter, CoreCLR, Blink/IL2CPP, Mock).
 *
 * Hard boundary rules (see CONSTRAINTS.md):
 *  - Must remain valid strict C11 (zero C++ syntax, zero STL).
 *  - Must NOT include any engine internal header or concrete VM header.
 *  - All managed objects cross this boundary as opaque uint64_t handles.
 *  - Backend creation defaults to no-JIT (`forbid_jit = 1`).
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PROSCENIA_SCRIPT_ABI_VERSION 1u
#define PROSCENIA_SCRIPT_ENTRY_SYMBOL "proscenia_script_backend_entry_v1"

typedef uint64_t proscenia_vm_assembly_t;
typedef uint64_t proscenia_vm_class_t;
typedef uint64_t proscenia_vm_method_t;
typedef uint64_t proscenia_vm_object_t;
typedef uint64_t proscenia_vm_gc_handle_t;

#define PROSCENIA_VM_HANDLE_NULL ((uint64_t)0u)

typedef struct proscenia_script_host proscenia_script_host_t;

typedef enum proscenia_script_status {
    PROSCENIA_SCRIPT_OK = 0,
    PROSCENIA_SCRIPT_ERR_INVALID_ARG = 1,
    PROSCENIA_SCRIPT_ERR_UNSUPPORTED = 2,
    PROSCENIA_SCRIPT_ERR_NOT_FOUND = 3,
    PROSCENIA_SCRIPT_ERR_ABI_MISMATCH = 4,
    PROSCENIA_SCRIPT_ERR_JIT_FORBIDDEN = 5,
    PROSCENIA_SCRIPT_ERR_EXCEPTION = 6,
    PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY = 7,
    PROSCENIA_SCRIPT_ERR_IO = 8,
    PROSCENIA_SCRIPT_ERR_INTERNAL = 9
} proscenia_script_status_t;

typedef enum proscenia_script_caps {
    PROSCENIA_SCRIPT_CAP_NONE = 0u,
    PROSCENIA_SCRIPT_CAP_CIL_ASSEMBLIES = 1u << 0, /* Mono / LeanCLR / CoreCLR */
    PROSCENIA_SCRIPT_CAP_WIN64_IL2CPP = 1u << 1,   /* Blink + GameAssembly.dll */
    PROSCENIA_SCRIPT_CAP_NO_JIT = 1u << 2,         /* Pure interpreter / AOT hybrid */
    PROSCENIA_SCRIPT_CAP_MULTITHREAD = 1u << 3,
    PROSCENIA_SCRIPT_CAP_REFLECTION = 1u << 4,
    PROSCENIA_SCRIPT_CAP_PINVOKE = 1u << 5,
    PROSCENIA_SCRIPT_CAP_GC_HANDLES = 1u << 6
} proscenia_script_caps_t;

typedef enum proscenia_value_kind {
    PROSCENIA_VAL_VOID = 0,
    PROSCENIA_VAL_BOOL = 1,
    PROSCENIA_VAL_I32 = 2,
    PROSCENIA_VAL_I64 = 3,
    PROSCENIA_VAL_U32 = 4,
    PROSCENIA_VAL_U64 = 5,
    PROSCENIA_VAL_F32 = 6,
    PROSCENIA_VAL_F64 = 7,
    PROSCENIA_VAL_PTR = 8,
    PROSCENIA_VAL_OBJECT = 9,
    PROSCENIA_VAL_UTF8_VIEW = 10,
    PROSCENIA_VAL_VEC2 = 11,
    PROSCENIA_VAL_VEC3 = 12,
    PROSCENIA_VAL_VEC4 = 13,
    PROSCENIA_VAL_QUAT = 14,
    PROSCENIA_VAL_BYTES = 15
} proscenia_value_kind_t;

typedef struct proscenia_utf8_view {
    const char *data;
    size_t length;
} proscenia_utf8_view_t;

typedef enum proscenia_field_kind {
    PROSCENIA_FIELD_UNSUPPORTED = 0,
    PROSCENIA_FIELD_BOOL = 1,
    PROSCENIA_FIELD_I8 = 2,
    PROSCENIA_FIELD_U8 = 3,
    PROSCENIA_FIELD_I16 = 4,
    PROSCENIA_FIELD_U16 = 5,
    PROSCENIA_FIELD_CHAR = 6,
    PROSCENIA_FIELD_I32 = 7,
    PROSCENIA_FIELD_U32 = 8,
    PROSCENIA_FIELD_I64 = 9,
    PROSCENIA_FIELD_U64 = 10,
    PROSCENIA_FIELD_F32 = 11,
    PROSCENIA_FIELD_F64 = 12,
    PROSCENIA_FIELD_STRING = 13,
    PROSCENIA_FIELD_UNITY_OBJECT = 14,
    PROSCENIA_FIELD_SERIALIZABLE_VALUE = 15,
    PROSCENIA_FIELD_SERIALIZABLE_CLASS = 16,
    PROSCENIA_FIELD_ARRAY = 17,
    PROSCENIA_FIELD_LIST = 18
} proscenia_field_kind_t;

typedef struct proscenia_field_desc {
    const char *name;
    uint32_t field_id;
    uint32_t is_serialize_reference;
    proscenia_field_kind_t kind;
    proscenia_field_kind_t elem_kind;
    uint32_t scalar_size;
    proscenia_vm_class_t value_class;
} proscenia_field_desc_t;

typedef struct proscenia_abi_vec2 {
    float x;
    float y;
} proscenia_abi_vec2_t;

typedef struct proscenia_abi_vec3 {
    float x;
    float y;
    float z;
} proscenia_abi_vec3_t;

typedef struct proscenia_abi_vec4 {
    float x;
    float y;
    float z;
    float w;
} proscenia_abi_vec4_t;

typedef struct proscenia_abi_bytes {
    uint8_t data[64];
    uint32_t size;
} proscenia_abi_bytes_t;

typedef struct proscenia_value {
    proscenia_value_kind_t kind;
    union {
        int32_t b;
        int32_t i32;
        int64_t i64;
        uint32_t u32;
        uint64_t u64;
        float f32;
        double f64;
        void *ptr;
        proscenia_vm_object_t obj;
        proscenia_utf8_view_t utf8;
        proscenia_abi_vec2_t v2;
        proscenia_abi_vec3_t v3;
        proscenia_abi_vec4_t v4;
        proscenia_abi_bytes_t bytes;
    } as;
} proscenia_value_t;

/* Caller-provided fixed error buffer to avoid cross-allocator frees. */
typedef struct proscenia_error_buf {
    char *data;
    size_t capacity;
} proscenia_error_buf_t;

typedef struct proscenia_script_stats {
    uint64_t method_invokes;
    uint64_t icall_invokes;
    uint64_t gc_collections;
    uint64_t managed_heap_bytes;
    uint64_t loaded_assemblies;
} proscenia_script_stats_t;

typedef struct proscenia_script_host_config {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t forbid_jit; /* 1 by default (iOS App Store no-JIT constraint). */
    uint32_t enable_debug_trace;
    const char *managed_dir_utf8; /* Optional path to game Managed/ directory. */
    const char *bcl_dir_utf8;     /* Optional path to runtime BCL directory. */
    const char *game_data_utf8;   /* Optional path to <Player>_Data root. */
    void (*log_fn)(int32_t level, const char *utf8_msg, void *user_data);
    void *log_user_data;
} proscenia_script_host_config_t;

typedef proscenia_script_status_t (*proscenia_icall_fn)(
    void *user_data,
    proscenia_script_host_t *host,
    uint32_t argc,
    const proscenia_value_t *argv,
    proscenia_value_t *out_result,
    proscenia_error_buf_t *out_err
);

typedef struct proscenia_script_host_vtable {
    uint32_t struct_size;
    uint32_t abi_version;
    const char *backend_name;
    uint32_t capabilities; /* Bitwise OR of proscenia_script_caps_t. */

    void (*destroy)(proscenia_script_host_t *host);
    proscenia_script_status_t (*init)(
        proscenia_script_host_t *host,
        const proscenia_script_host_config_t *config,
        proscenia_error_buf_t *out_err
    );
    proscenia_script_status_t (*shutdown)(proscenia_script_host_t *host);

    proscenia_script_status_t (*register_icall)(
        proscenia_script_host_t *host,
        const char *signature_utf8,
        proscenia_icall_fn fn,
        void *user_data
    );
    proscenia_script_status_t (*invoke_icall)(
        proscenia_script_host_t *host,
        const char *signature_utf8,
        uint32_t argc,
        const proscenia_value_t *argv,
        proscenia_value_t *out_result,
        proscenia_error_buf_t *out_err
    );

    proscenia_script_status_t (*load_assembly_bytes)(
        proscenia_script_host_t *host,
        const char *assembly_name_utf8,
        const uint8_t *bytes,
        size_t size,
        proscenia_vm_assembly_t *out_assembly,
        proscenia_error_buf_t *out_err
    );
    proscenia_script_status_t (*load_assembly_file)(
        proscenia_script_host_t *host,
        const char *path_utf8,
        proscenia_vm_assembly_t *out_assembly,
        proscenia_error_buf_t *out_err
    );

    proscenia_script_status_t (*find_class)(
        proscenia_script_host_t *host,
        proscenia_vm_assembly_t assembly,
        const char *namespace_utf8,
        const char *class_name_utf8,
        proscenia_vm_class_t *out_class
    );
    proscenia_script_status_t (*find_method)(
        proscenia_script_host_t *host,
        proscenia_vm_class_t klass,
        const char *method_name_utf8,
        uint32_t param_count,
        proscenia_vm_method_t *out_method
    );

    proscenia_script_status_t (*create_object)(
        proscenia_script_host_t *host,
        proscenia_vm_class_t klass,
        proscenia_vm_object_t *out_object,
        proscenia_error_buf_t *out_err
    );

    proscenia_script_status_t (*retain_handle)(
        proscenia_script_host_t *host,
        proscenia_vm_object_t obj,
        int32_t is_weak,
        proscenia_vm_gc_handle_t *out_handle
    );
    proscenia_script_status_t (*release_handle)(
        proscenia_script_host_t *host,
        proscenia_vm_gc_handle_t handle
    );
    proscenia_script_status_t (*resolve_handle)(
        proscenia_script_host_t *host,
        proscenia_vm_gc_handle_t handle,
        proscenia_vm_object_t *out_obj
    );

    proscenia_script_status_t (*invoke_method)(
        proscenia_script_host_t *host,
        proscenia_vm_method_t method,
        proscenia_vm_object_t instance_or_null,
        uint32_t argc,
        const proscenia_value_t *argv,
        proscenia_value_t *out_result,
        proscenia_error_buf_t *out_err
    );

    proscenia_script_status_t (*collect_garbage)(
        proscenia_script_host_t *host,
        int32_t full_collection
    );
    proscenia_script_status_t (*get_stats)(
        proscenia_script_host_t *host,
        proscenia_script_stats_t *out_stats
    );

    /* Optional thread attachment hooks (may be NULL on single-threaded backends). */
    proscenia_script_status_t (*attach_current_thread)(proscenia_script_host_t *host);
    proscenia_script_status_t (*detach_current_thread)(proscenia_script_host_t *host);

    /* Optional instance pointer-field accessors (e.g. IntPtr m_CachedPtr; may be NULL). */
    proscenia_script_status_t (*set_field_ptr)(
        proscenia_script_host_t *host,
        proscenia_vm_object_t obj,
        const char *field_name_utf8,
        void *ptr_value
    );
    proscenia_script_status_t (*get_field_ptr)(
        proscenia_script_host_t *host,
        proscenia_vm_object_t obj,
        const char *field_name_utf8,
        void **out_ptr_value
    );
    /* Optional managed byte[] allocation (may be NULL if unsupported by backend). */
    proscenia_script_status_t (*create_byte_array)(
        proscenia_script_host_t *host,
        const uint8_t *data,
        size_t length,
        proscenia_vm_object_t *out_array,
        proscenia_error_buf_t *out_err
    );
    /* Optional object construction from a runtime System.Type object (runs 0-arg .ctor if present). */
    proscenia_script_status_t (*create_object_from_type)(
        proscenia_script_host_t *host,
        proscenia_vm_object_t system_type_obj,
        proscenia_vm_object_t *out_object,
        proscenia_error_buf_t *out_err
    );
    /* Optional managed reference-field setter (may be NULL if unsupported by backend). */
    proscenia_script_status_t (*set_field_object)(
        proscenia_script_host_t *host,
        proscenia_vm_object_t obj,
        const char *field_name_utf8,
        proscenia_vm_object_t value_obj
    );
    /* Optional managed string[] allocation from UTF-8 views (may be NULL). */
    proscenia_script_status_t (*create_string_array)(
        proscenia_script_host_t *host,
        const proscenia_utf8_view_t *items,
        size_t count,
        proscenia_vm_object_t *out_array,
        proscenia_error_buf_t *out_err
    );
    /* Optional unmanaged handle ID matching System.Runtime.InteropServices.GCHandle.ToIntPtr. */
    proscenia_script_status_t (*get_gc_handle_intptr)(
        proscenia_script_host_t *host,
        proscenia_vm_gc_handle_t handle,
        void **out_intptr
    );
    /* Optional managed assignability check against a runtime System.Type object. */
    proscenia_script_status_t (*is_instance_of_type)(
        proscenia_script_host_t *host,
        proscenia_vm_object_t obj,
        proscenia_vm_object_t system_type_obj,
        int32_t *out_is_instance
    );
    /* Optional class handle query for an existing managed object instance. */
    proscenia_script_status_t (*get_object_class)(
        proscenia_script_host_t *host,
        proscenia_vm_object_t obj,
        proscenia_vm_class_t *out_class
    );
    /* Optional Unity-serializable field enumeration (base-to-derived declaration order). */
    proscenia_script_status_t (*get_serializable_fields)(
        proscenia_script_host_t *host,
        proscenia_vm_class_t klass,
        proscenia_field_desc_t *out_fields,
        size_t max_fields,
        size_t *out_count
    );
    /* Optional typed field setter by opaque field_id (supports scalars, UTF-8 string, object, boxed struct). */
    proscenia_script_status_t (*set_field_data)(
        proscenia_script_host_t *host,
        proscenia_vm_object_t obj,
        uint32_t field_id,
        proscenia_field_kind_t kind,
        const void *data_ptr,
        size_t data_size
    );
    /* Optional array (T[]) or List<T> field populator from an array of proscenia_value_t elements. */
    proscenia_script_status_t (*set_field_list_or_array)(
        proscenia_script_host_t *host,
        proscenia_vm_object_t obj,
        uint32_t field_id,
        proscenia_field_kind_t container_kind,
        proscenia_vm_class_t elem_class,
        proscenia_field_kind_t elem_kind,
        const proscenia_value_t *elements,
        size_t element_count
    );
    /* Optional managed reference-type array allocation (elem_class == 0 uses System.Object). */
    proscenia_script_status_t (*create_object_array)(
        proscenia_script_host_t *host,
        proscenia_vm_class_t elem_class,
        const proscenia_vm_object_t *items,
        size_t count,
        proscenia_vm_object_t *out_array,
        proscenia_error_buf_t *out_err
    );
    /* Optional managed reference-type array allocation typed by a runtime System.Type object. */
    proscenia_script_status_t (*create_object_array_from_type)(
        proscenia_script_host_t *host,
        proscenia_vm_object_t system_type_obj,
        const proscenia_vm_object_t *items,
        size_t count,
        proscenia_vm_object_t *out_array,
        proscenia_error_buf_t *out_err
    );
    /* Optional raw scalar/struct instance-field reader (e.g. UnityEngine.Color m_Color; may be NULL). */
    proscenia_script_status_t (*get_field_bytes)(
        proscenia_script_host_t *host,
        proscenia_vm_object_t obj,
        const char *field_name_utf8,
        void *out_buf,
        size_t buf_size,
        size_t *out_size
    );
    /* Optional read-only view of a managed 1D array's contiguous element buffer (may be NULL). */
    proscenia_script_status_t (*get_array_data)(
        proscenia_script_host_t *host,
        proscenia_vm_object_t array_obj,
        const void **out_data,
        size_t *out_length,
        size_t *out_elem_size
    );
    /* Optional managed System.String allocation from a UTF-8 view (may be NULL). */
    proscenia_script_status_t (*create_string)(
        proscenia_script_host_t *host,
        proscenia_utf8_view_t utf8,
        proscenia_vm_object_t *out_string,
        proscenia_error_buf_t *out_err
    );
    /* Optional managed zero-initialized float[] allocation (may be NULL). */
    proscenia_script_status_t (*create_float_array)(
        proscenia_script_host_t *host,
        size_t length,
        proscenia_vm_object_t *out_array,
        proscenia_error_buf_t *out_err
    );
    /* Optional write into a managed 1D array's contiguous element buffer (may be NULL). */
    proscenia_script_status_t (*write_array_data)(
        proscenia_script_host_t *host,
        proscenia_vm_object_t array_obj,
        size_t element_offset,
        const void *src_data,
        size_t byte_length
    );
    /* Optional typed field reader by opaque field_id (symmetric with set_field_data; may be NULL).
     * For scalar kinds, copies raw bytes into out_buf and writes byte length to *out_size.
     * For STRING/UNITY_OBJECT/SERIALIZABLE_CLASS/ARRAY/LIST, writes proscenia_vm_object_t.
     * For SERIALIZABLE_VALUE, boxes the struct field and writes the boxed proscenia_vm_object_t. */
    proscenia_script_status_t (*get_field_data)(
        proscenia_script_host_t *host,
        proscenia_vm_object_t obj,
        uint32_t field_id,
        proscenia_field_kind_t kind,
        void *out_buf,
        size_t buf_size,
        size_t *out_size
    );
    /* Optional UTF-8 reader for a managed System.String handle (may be NULL).
     * Copies up to buf_size bytes to out_buf and writes full UTF-8 byte length to *out_len. */
    proscenia_script_status_t (*read_string_utf8)(
        proscenia_script_host_t *host,
        proscenia_vm_object_t string_obj,
        char *out_buf,
        size_t buf_size,
        size_t *out_len
    );
    /* Optional value-type boxing from raw contiguous bytes (e.g. struct arrays; may be NULL). */
    proscenia_script_status_t (*box_value_bytes)(
        proscenia_script_host_t *host,
        proscenia_vm_class_t value_class,
        const void *data_ptr,
        size_t data_size,
        proscenia_vm_object_t *out_object
    );
} proscenia_script_host_vtable_t;

struct proscenia_script_host {
    const proscenia_script_host_vtable_t *vtable;
    void *impl;
};

/* Descriptor exported by static factories or dynamically loaded backend plugins. */
typedef struct proscenia_script_backend_descriptor {
    uint32_t struct_size;
    uint32_t abi_version;
    const char *backend_name;
    uint32_t capabilities;
    proscenia_script_status_t (*create_host)(
        proscenia_script_host_t **out_host,
        proscenia_error_buf_t *out_err
    );
} proscenia_script_backend_descriptor_t;

typedef const proscenia_script_backend_descriptor_t *(*proscenia_script_backend_entry_fn)(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* PROSCENIA_SCRIPT_ABI_HOST_H */
