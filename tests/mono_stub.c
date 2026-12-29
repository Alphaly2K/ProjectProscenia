#include "mono_c_abi.h"

#include <stdlib.h>
#include <string.h>

/* Minimal C11 stub implementing core Mono Embedding API + Unity-Mono fork hooks
 * strictly for unit-testing proscenia_backend_mono without requiring a prebuilt
 * libmonobdwgc-2.0.dylib. */

struct MonoDomain {
    int config_set;
    int cleaned_up;
};
struct MonoImage {
    char name[64];
};
struct MonoAssembly {
    MonoImage image;
};
struct MonoType {
    int32_t kind;
    int32_t size;
    MonoClass *klass;
};
struct MonoClassField {
    const char *name;
    MonoType type;
    uint32_t flags;
    size_t offset;
};
struct MonoMethodSignature {
    MonoType ret;
    int32_t is_instance;
    uint32_t param_count;
    MonoType params[2];
};
struct MonoMethod {
    const char *name;
    int32_t params;
    MonoMethodSignature sig;
};
struct MonoClass {
    const char *ns;
    const char *name;
    MonoClass *parent;
    int32_t is_valuetype;
    int32_t elem_size;
    MonoClassField fields[2];
    MonoMethod methods[3];
};
struct MonoObject {
    MonoClass *klass;
    uint8_t data[64];
};
struct MonoString {
    MonoObject obj;
    char utf8[128];
};
struct MonoArray {
    MonoObject obj;
    uintptr_t length;
    int32_t elem_size;
    uint8_t *buf;
};
struct MonoThread {
    int dummy;
};

static MonoDomain g_domain;
static MonoAssembly g_assembly;
static MonoClass g_object_cls;
static MonoClass g_byte_cls;
static MonoClass g_single_cls;
static MonoClass g_string_cls;
static MonoClass g_test_cls;
static MonoThread g_thread;
static MonoObject *g_gc_slots[64];
static uint32_t g_next_gc = 1;
static const char *g_last_icall_name = NULL;
static const void *g_last_icall_fn = NULL;
static int g_unity_hostname_set = 0;

static void init_classes(void) {
    memset(&g_object_cls, 0, sizeof(g_object_cls));
    g_object_cls.name = "Object";
    g_object_cls.elem_size = (int32_t)sizeof(void *);

    memset(&g_byte_cls, 0, sizeof(g_byte_cls));
    g_byte_cls.name = "Byte";
    g_byte_cls.is_valuetype = 1;
    g_byte_cls.elem_size = 1;

    memset(&g_single_cls, 0, sizeof(g_single_cls));
    g_single_cls.name = "Single";
    g_single_cls.is_valuetype = 1;
    g_single_cls.elem_size = 4;

    memset(&g_string_cls, 0, sizeof(g_string_cls));
    g_string_cls.name = "String";
    g_string_cls.elem_size = (int32_t)sizeof(void *);

    memset(&g_test_cls, 0, sizeof(g_test_cls));
    g_test_cls.ns = "TestNs";
    g_test_cls.name = "Widget";
    g_test_cls.parent = &g_object_cls;
    g_test_cls.elem_size = (int32_t)sizeof(void *);
    g_test_cls.fields[0].name = "m_CachedPtr";
    g_test_cls.fields[0].type.kind = PROSCENIA_MONO_TYPE_I;
    g_test_cls.fields[0].type.size = 8;
    g_test_cls.fields[0].offset = 0;
    g_test_cls.fields[1].name = "m_Title";
    g_test_cls.fields[1].type.kind = PROSCENIA_MONO_TYPE_STRING;
    g_test_cls.fields[1].type.size = (int32_t)sizeof(void *);
    g_test_cls.fields[1].offset = 8;

    g_test_cls.methods[0].name = "Add";
    g_test_cls.methods[0].params = 2;
    g_test_cls.methods[0].sig.ret.kind = PROSCENIA_MONO_TYPE_I4;
    g_test_cls.methods[1].name = "GetTitle";
    g_test_cls.methods[1].params = 0;
    g_test_cls.methods[1].sig.ret.kind = PROSCENIA_MONO_TYPE_STRING;
    g_test_cls.methods[2].name = "Triple";
    g_test_cls.methods[2].params = 1;
    g_test_cls.methods[2].sig.is_instance = 0;
    g_test_cls.methods[2].sig.param_count = 1;
    g_test_cls.methods[2].sig.params[0].kind = PROSCENIA_MONO_TYPE_I4;
    g_test_cls.methods[2].sig.ret.kind = PROSCENIA_MONO_TYPE_I4;
}

void mono_set_assemblies_path(const char *path) { (void)path; }

MonoDomain *mono_jit_init_version(const char *root_domain_name, const char *runtime_version) {
    (void)root_domain_name;
    (void)runtime_version;
    init_classes();
    memset(&g_domain, 0, sizeof(g_domain));
    memset(g_gc_slots, 0, sizeof(g_gc_slots));
    g_next_gc = 1;
    return &g_domain;
}

void mono_jit_cleanup(MonoDomain *domain) {
    if (domain) domain->cleaned_up = 1;
}

MonoDomain *mono_domain_get(void) { return &g_domain; }

MonoImage *mono_image_open_from_data_with_name(char *data, uint32_t data_len, int32_t need_copy,
                                               MonoImageOpenStatus *status, int32_t refonly,
                                               const char *name) {
    (void)data;
    (void)data_len;
    (void)need_copy;
    (void)refonly;
    if (status) *status = PROSCENIA_MONO_IMAGE_OK;
    if (name) {
        size_t n = strlen(name);
        if (n >= sizeof(g_assembly.image.name)) n = sizeof(g_assembly.image.name) - 1;
        memcpy(g_assembly.image.name, name, n);
        g_assembly.image.name[n] = '\0';
    }
    return &g_assembly.image;
}

MonoAssembly *mono_assembly_load_from_full(MonoImage *image, const char *fname,
                                           MonoImageOpenStatus *status, int32_t refonly) {
    (void)image;
    (void)fname;
    (void)refonly;
    if (status) *status = PROSCENIA_MONO_IMAGE_OK;
    return &g_assembly;
}

MonoAssembly *mono_domain_assembly_open(MonoDomain *domain, const char *name) {
    (void)domain;
    (void)name;
    return &g_assembly;
}

MonoImage *mono_assembly_get_image(MonoAssembly *assembly) {
    return assembly ? &assembly->image : NULL;
}

MonoClass *mono_class_from_name(MonoImage *image, const char *ns, const char *name) {
    (void)image;
    if (name && strcmp(name, "Widget") == 0 && (!ns || strcmp(ns, "TestNs") == 0)) {
        return &g_test_cls;
    }
    return NULL;
}

MonoClass *mono_class_from_mono_type(MonoType *type) {
    return type ? type->klass : NULL;
}

MonoClass *mono_class_get_parent(MonoClass *klass) {
    return klass ? klass->parent : NULL;
}

const char *mono_class_get_name(MonoClass *klass) {
    return klass ? klass->name : "";
}

int32_t mono_class_is_valuetype(MonoClass *klass) {
    return klass ? klass->is_valuetype : 0;
}

int32_t mono_class_is_subclass_of(MonoClass *klass, MonoClass *klassc, int32_t check_interfaces) {
    (void)check_interfaces;
    while (klass) {
        if (klass == klassc) return 1;
        klass = klass->parent;
    }
    return 0;
}

MonoClass *mono_get_object_class(void) { return &g_object_cls; }
MonoClass *mono_get_byte_class(void) { return &g_byte_cls; }
MonoClass *mono_get_single_class(void) { return &g_single_cls; }
MonoClass *mono_get_string_class(void) { return &g_string_cls; }

MonoMethod *mono_class_get_method_from_name(MonoClass *klass, const char *name,
                                            int32_t param_count) {
    if (!klass || !name) return NULL;
    for (int i = 0; i < 3; ++i) {
        if (klass->methods[i].name && strcmp(klass->methods[i].name, name) == 0 &&
            (param_count < 0 || klass->methods[i].params == param_count)) {
            return &klass->methods[i];
        }
    }
    return NULL;
}

MonoMethodSignature *mono_method_signature(MonoMethod *method) {
    return method ? &method->sig : NULL;
}

MonoType *mono_signature_get_return_type(MonoMethodSignature *sig) {
    return sig ? &sig->ret : NULL;
}

int32_t mono_signature_is_instance(MonoMethodSignature *sig) {
    return sig ? sig->is_instance : 0;
}

uint32_t mono_signature_get_param_count(MonoMethodSignature *sig) {
    return sig ? sig->param_count : 0u;
}

MonoType *mono_signature_get_params(MonoMethodSignature *sig, void **iter) {
    if (!sig || !iter) return NULL;
    uintptr_t idx = (uintptr_t)(*iter);
    if (idx >= sig->param_count || idx >= 2) return NULL;
    *iter = (void *)(idx + 1);
    return &sig->params[idx];
}

int32_t mono_type_is_byref(MonoType *type) {
    (void)type;
    return 0;
}

MonoClassField *mono_class_get_field_from_name(MonoClass *klass, const char *name) {
    if (!klass || !name) return NULL;
    for (int i = 0; i < 2; ++i) {
        if (klass->fields[i].name && strcmp(klass->fields[i].name, name) == 0) {
            return &klass->fields[i];
        }
    }
    return NULL;
}

MonoClassField *mono_class_get_fields(MonoClass *klass, void **iter) {
    if (!klass || !iter) return NULL;
    uintptr_t idx = (uintptr_t)(*iter);
    if (idx >= 2 || !klass->fields[idx].name) return NULL;
    *iter = (void *)(idx + 1);
    return &klass->fields[idx];
}

const char *mono_field_get_name(MonoClassField *field) {
    return field ? field->name : "";
}

MonoType *mono_field_get_type(MonoClassField *field) {
    return field ? &field->type : NULL;
}

uint32_t mono_field_get_flags(MonoClassField *field) {
    return field ? field->flags : 0u;
}

void mono_field_get_value(MonoObject *obj, MonoClassField *field, void *value) {
    if (!obj || !field || !value) return;
    memcpy(value, obj->data + field->offset, (size_t)field->type.size);
}

void mono_field_set_value(MonoObject *obj, MonoClassField *field, void *value) {
    if (!obj || !field || !value) return;
    memcpy(obj->data + field->offset, value, (size_t)field->type.size);
}

void mono_field_set_value_object(MonoDomain *domain, MonoObject *obj, MonoClassField *field,
                                 MonoObject *value) {
    (void)domain;
    if (!obj || !field) return;
    memcpy(obj->data + field->offset, &value, sizeof(value));
}

int32_t mono_type_get_type(MonoType *type) { return type ? type->kind : 0; }
int32_t mono_type_size(MonoType *type, int32_t *alignment) {
    if (alignment) *alignment = type ? type->size : 0;
    return type ? type->size : 0;
}
MonoType *mono_reflection_type_get_type(MonoReflectionType *reftype) {
    (void)reftype;
    return NULL;
}

MonoObject *mono_object_new(MonoDomain *domain, MonoClass *klass) {
    (void)domain;
    MonoObject *o = (MonoObject *)calloc(1, sizeof(MonoObject));
    if (o) o->klass = klass;
    return o;
}

MonoClass *mono_object_get_class(MonoObject *obj) { return obj ? obj->klass : NULL; }
void mono_runtime_object_init(MonoObject *this_obj) { (void)this_obj; }

MonoObject *mono_runtime_invoke(MonoMethod *method, void *obj, void **params, MonoObject **exc) {
    if (exc) *exc = NULL;
    if (!method) return NULL;
    if (strcmp(method->name, "Add") == 0 && params) {
        int32_t a = *(int32_t *)params[0];
        int32_t b = *(int32_t *)params[1];
        int32_t sum = a + b;
        MonoObject *box = (MonoObject *)calloc(1, sizeof(MonoObject));
        memcpy(box->data, &sum, sizeof(sum));
        return box;
    }
    if (strcmp(method->name, "GetTitle") == 0 && obj) {
        MonoObject *o = (MonoObject *)obj;
        MonoObject *str = NULL;
        memcpy(&str, o->data + 8, sizeof(str));
        return str;
    }
    return NULL;
}

void *mono_object_unbox(MonoObject *obj) { return obj ? obj->data : NULL; }

MonoObject *mono_value_box(MonoDomain *domain, MonoClass *klass, void *val) {
    (void)domain;
    MonoObject *o = (MonoObject *)calloc(1, sizeof(MonoObject));
    if (o) {
        o->klass = klass;
        if (val) memcpy(o->data, val, 4);
    }
    return o;
}

static const char *g_icall_names[8];
static const void *g_icall_fns[8];
static int g_icall_count = 0;

void mono_add_internal_call(const char *name, const void *method) {
    g_last_icall_name = name;
    g_last_icall_fn = method;
    if (g_icall_count < 8) {
        g_icall_names[g_icall_count] = name;
        g_icall_fns[g_icall_count] = method;
        ++g_icall_count;
    }
}

MonoString *mono_string_new(MonoDomain *domain, const char *text) {
    (void)domain;
    MonoString *s = (MonoString *)calloc(1, sizeof(MonoString));
    if (s) {
        s->obj.klass = &g_string_cls;
        if (text) {
            size_t n = strlen(text);
            if (n >= sizeof(s->utf8)) n = sizeof(s->utf8) - 1;
            memcpy(s->utf8, text, n);
            s->utf8[n] = '\0';
        }
    }
    return s;
}

char *mono_string_to_utf8(MonoString *string_obj) {
    if (!string_obj) return NULL;
    size_t n = strlen(string_obj->utf8);
    char *copy = (char *)malloc(n + 1);
    if (copy) memcpy(copy, string_obj->utf8, n + 1);
    return copy;
}

void mono_free(void *ptr) { free(ptr); }

MonoArray *mono_array_new(MonoDomain *domain, MonoClass *eclass, uintptr_t n) {
    (void)domain;
    MonoArray *a = (MonoArray *)calloc(1, sizeof(MonoArray));
    if (!a) return NULL;
    a->obj.klass = eclass ? eclass : &g_object_cls;
    a->length = n;
    a->elem_size = a->obj.klass->elem_size > 0 ? a->obj.klass->elem_size : (int32_t)sizeof(void *);
    a->buf = (uint8_t *)calloc(n > 0 ? n : 1, (size_t)a->elem_size);
    return a;
}

uintptr_t mono_array_length(MonoArray *array) { return array ? array->length : 0; }
char *mono_array_addr_with_size(MonoArray *array, int32_t size, uintptr_t idx) {
    if (!array || !array->buf) return NULL;
    return (char *)(array->buf + idx * (uintptr_t)size);
}
int32_t mono_array_element_size(MonoClass *klass) {
    return klass && klass->elem_size > 0 ? klass->elem_size : (int32_t)sizeof(void *);
}

MonoGCHandle mono_gchandle_new(MonoObject *obj, int32_t pinned) {
    (void)pinned;
    if (g_next_gc >= 64) return 0;
    uint32_t h = g_next_gc++;
    g_gc_slots[h] = obj;
    return h;
}
MonoGCHandle mono_gchandle_new_weakref(MonoObject *obj, int32_t track) {
    (void)track;
    return mono_gchandle_new(obj, 0);
}
MonoObject *mono_gchandle_get_target(MonoGCHandle gchandle) {
    return (gchandle > 0 && gchandle < 64) ? g_gc_slots[gchandle] : NULL;
}
void mono_gchandle_free(MonoGCHandle gchandle) {
    if (gchandle > 0 && gchandle < 64) g_gc_slots[gchandle] = NULL;
}

void mono_gc_collect(int32_t max_generation) { (void)max_generation; }
int64_t mono_gc_get_used_size(void) { return 4096; }
int64_t mono_gc_get_heap_size(void) { return 65536; }

MonoThread *mono_thread_attach(MonoDomain *domain) {
    (void)domain;
    return &g_thread;
}
void mono_thread_detach(MonoThread *thread) { (void)thread; }

/* Unity-Technologies/mono fork extension hooks */
void mono_unity_set_embeddinghostname(const char *name) {
    g_unity_hostname_set = (name && strcmp(name, "Proscenia") == 0) ? 1 : 0;
}
void mono_unity_domain_set_config(MonoDomain *domain, const char *base_dir,
                                  const char *config_file_name) {
    (void)base_dir;
    (void)config_file_name;
    if (domain) domain->config_set = 1;
}
void mono_unity_jit_cleanup(MonoDomain *domain) {
    if (domain) domain->cleaned_up = g_unity_hostname_set ? 2 : 1;
}
void mono_unity_set_vprintf_func(MonoVPrintfFunc func) { (void)func; }
void mono_set_signal_chaining(int32_t chain_signals) { (void)chain_signals; }
void mono_set_crash_chaining(int32_t chain_crashes) { (void)chain_crashes; }

int proscenia_mono_stub_verify_icall(const char *expected_name) {
    return (g_last_icall_name && expected_name && strcmp(g_last_icall_name, expected_name) == 0 &&
            g_last_icall_fn != NULL)
               ? 1
               : 0;
}

int32_t proscenia_mono_stub_call_icall_i32(const char *name, int32_t arg) {
    for (int i = 0; i < g_icall_count; ++i) {
        if (g_icall_names[i] && name && strcmp(g_icall_names[i], name) == 0 && g_icall_fns[i]) {
            typedef int32_t (*Fn)(int32_t);
            Fn fn = (Fn)(g_icall_fns[i]);
            return fn(arg);
        }
    }
    return -999999;
}
