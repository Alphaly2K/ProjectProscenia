#ifndef PROSCENIA_MONO_C_ABI_H
#define PROSCENIA_MONO_C_ABI_H

/*
 * Minimal pure-C subset of the Mono Embedding C API (MIT) and optional
 * Unity-Technologies/mono fork extension hooks, resolved dynamically via dlsym.
 * No Mono headers or binaries are vendored in this repository.
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MonoDomain MonoDomain;
typedef struct MonoAssembly MonoAssembly;
typedef struct MonoImage MonoImage;
typedef struct MonoClass MonoClass;
typedef struct MonoMethod MonoMethod;
typedef struct MonoMethodSignature MonoMethodSignature;
typedef struct MonoType MonoType;
typedef struct MonoClassField MonoClassField;
typedef struct MonoObject MonoObject;
typedef struct MonoString MonoString;
typedef struct MonoArray MonoArray;
typedef struct MonoThread MonoThread;
typedef struct MonoReflectionType MonoReflectionType;
typedef struct MonoException MonoException;

typedef int32_t MonoImageOpenStatus;
typedef uint32_t MonoGCHandle;
typedef void (*MonoVPrintfFunc)(const char *string, va_list args);

enum {
    PROSCENIA_MONO_IMAGE_OK = 0,
    PROSCENIA_MONO_TYPE_VOID = 0x01,
    PROSCENIA_MONO_TYPE_BOOLEAN = 0x02,
    PROSCENIA_MONO_TYPE_CHAR = 0x03,
    PROSCENIA_MONO_TYPE_I1 = 0x04,
    PROSCENIA_MONO_TYPE_U1 = 0x05,
    PROSCENIA_MONO_TYPE_I2 = 0x06,
    PROSCENIA_MONO_TYPE_U2 = 0x07,
    PROSCENIA_MONO_TYPE_I4 = 0x08,
    PROSCENIA_MONO_TYPE_U4 = 0x09,
    PROSCENIA_MONO_TYPE_I8 = 0x0a,
    PROSCENIA_MONO_TYPE_U8 = 0x0b,
    PROSCENIA_MONO_TYPE_R4 = 0x0c,
    PROSCENIA_MONO_TYPE_R8 = 0x0d,
    PROSCENIA_MONO_TYPE_STRING = 0x0e,
    PROSCENIA_MONO_TYPE_PTR = 0x0f,
    PROSCENIA_MONO_TYPE_VALUETYPE = 0x11,
    PROSCENIA_MONO_TYPE_CLASS = 0x12,
    PROSCENIA_MONO_TYPE_GENERICINST = 0x15,
    PROSCENIA_MONO_TYPE_I = 0x18,
    PROSCENIA_MONO_TYPE_U = 0x19,
    PROSCENIA_MONO_TYPE_OBJECT = 0x1c,
    PROSCENIA_MONO_TYPE_SZARRAY = 0x1d,
    PROSCENIA_MONO_FIELD_ATTR_STATIC = 0x0010,
    PROSCENIA_MONO_FIELD_ATTR_LITERAL = 0x0040,
    PROSCENIA_MONO_FIELD_ATTR_PUBLIC = 0x0006,
    PROSCENIA_MONO_FIELD_ATTR_ACCESS_MASK = 0x0007
};

typedef struct proscenia_mono_api {
    /* Core runtime lifecycle */
    void (*set_dirs)(const char *assembly_dir, const char *config_dir);
    void (*set_assemblies_path)(const char *path);
    MonoDomain *(*jit_init_version)(const char *root_domain_name, const char *runtime_version);
    void (*jit_cleanup)(MonoDomain *domain);
    MonoDomain *(*domain_get)(void);
    void (*dllmap_insert)(MonoImage *assembly, const char *dll, const char *func, const char *tdll,
                          const char *tfunc);

    /* Assemblies & images */
    MonoImage *(*image_open_from_data_with_name)(char *data, uint32_t data_len, int32_t need_copy,
                                                 MonoImageOpenStatus *status, int32_t refonly,
                                                 const char *name);
    MonoAssembly *(*assembly_load_from_full)(MonoImage *image, const char *fname,
                                             MonoImageOpenStatus *status, int32_t refonly);
    MonoAssembly *(*domain_assembly_open)(MonoDomain *domain, const char *name);
    MonoImage *(*assembly_get_image)(MonoAssembly *assembly);

    /* Classes, methods, fields */
    MonoClass *(*class_from_name)(MonoImage *image, const char *name_space, const char *name);
    MonoClass *(*class_from_mono_type)(MonoType *type);
    MonoClass *(*class_get_parent)(MonoClass *klass);
    MonoClass *(*class_get_nested_types)(MonoClass *klass, void **iter);
    const char *(*class_get_name)(MonoClass *klass);
    int32_t (*class_is_valuetype)(MonoClass *klass);
    int32_t (*class_is_enum)(MonoClass *klass);
    MonoType *(*class_enum_basetype)(MonoClass *klass);
    int32_t (*class_is_subclass_of)(MonoClass *klass, MonoClass *klassc, int32_t check_interfaces);
    MonoClass *(*get_object_class)(void);
    MonoClass *(*get_byte_class)(void);
    MonoClass *(*get_single_class)(void);
    MonoClass *(*get_string_class)(void);
    MonoMethod *(*class_get_method_from_name)(MonoClass *klass, const char *name,
                                              int32_t param_count);
    MonoMethod *(*class_get_methods)(MonoClass *klass, void **iter);
    const char *(*method_get_name)(MonoMethod *method);
    MonoMethodSignature *(*method_signature)(MonoMethod *method);
    MonoType *(*signature_get_return_type)(MonoMethodSignature *sig);
    int32_t (*signature_is_instance)(MonoMethodSignature *sig);
    uint32_t (*signature_get_param_count)(MonoMethodSignature *sig);
    MonoType *(*signature_get_params)(MonoMethodSignature *sig, void **iter);
    int32_t (*type_is_byref)(MonoType *type);
    MonoClassField *(*class_get_field_from_name)(MonoClass *klass, const char *name);
    MonoClassField *(*class_get_fields)(MonoClass *klass, void **iter);
    const char *(*field_get_name)(MonoClassField *field);
    MonoType *(*field_get_type)(MonoClassField *field);
    uint32_t (*field_get_flags)(MonoClassField *field);
    void (*field_get_value)(MonoObject *obj, MonoClassField *field, void *value);
    void (*field_set_value)(MonoObject *obj, MonoClassField *field, void *value);
    void (*field_set_value_object)(MonoDomain *domain, MonoObject *obj, MonoClassField *field,
                                   MonoObject *value);
    int32_t (*type_get_type)(MonoType *type);
    int32_t (*type_size)(MonoType *type, int32_t *alignment);
    MonoType *(*reflection_type_get_type)(MonoReflectionType *reftype);

    /* Objects, invocation, internal calls */
    MonoObject *(*object_new)(MonoDomain *domain, MonoClass *klass);
    MonoClass *(*object_get_class)(MonoObject *obj);
    void (*runtime_object_init)(MonoObject *this_obj);
    MonoObject *(*runtime_invoke)(MonoMethod *method, void *obj, void **params, MonoObject **exc);
    void *(*object_unbox)(MonoObject *obj);
    MonoObject *(*value_box)(MonoDomain *domain, MonoClass *klass, void *val);
    void (*add_internal_call)(const char *name, const void *method);

    /* Strings */
    MonoString *(*string_new)(MonoDomain *domain, const char *text);
    char *(*string_to_utf8)(MonoString *string_obj);
    void (*g_free)(void *ptr);

    /* Arrays */
    MonoArray *(*array_new)(MonoDomain *domain, MonoClass *eclass, uintptr_t n);
    uintptr_t (*array_length)(MonoArray *array);
    char *(*array_addr_with_size)(MonoArray *array, int32_t size, uintptr_t idx);
    int32_t (*array_element_size)(MonoClass *klass);

    /* GC & handles */
    MonoGCHandle (*gchandle_new)(MonoObject *obj, int32_t pinned);
    MonoGCHandle (*gchandle_new_weakref)(MonoObject *obj, int32_t track_resurrection);
    MonoObject *(*gchandle_get_target)(MonoGCHandle gchandle);
    void (*gchandle_free)(MonoGCHandle gchandle);
    void (*gc_collect)(int32_t max_generation);
    int64_t (*gc_get_used_size)(void);
    int64_t (*gc_get_heap_size)(void);

    /* Threading */
    MonoThread *(*thread_attach)(MonoDomain *domain);
    void (*thread_detach)(MonoThread *thread);

    /* Optional Unity-Technologies/mono fork extension hooks (loaded via dlsym). */
    void (*unity_set_embeddinghostname)(const char *name);
    void (*unity_domain_set_config)(MonoDomain *domain, const char *base_dir,
                                    const char *config_file_name);
    void (*unity_jit_cleanup)(MonoDomain *domain);
    void (*unity_set_vprintf_func)(MonoVPrintfFunc func);
    void (*set_signal_chaining)(int32_t chain_signals);
    void (*set_crash_chaining)(int32_t chain_crashes);
} proscenia_mono_api_t;

#ifdef __cplusplus
}
#endif

#endif /* PROSCENIA_MONO_C_ABI_H */
