#include "mono_backend.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>

namespace {

int g_checks = 0;

void check(bool cond, const char* msg) {
    ++g_checks;
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        std::exit(1);
    }
}

proscenia_script_status_t test_icall_fn(void*, proscenia_script_host_t*, uint32_t argc,
                                        const proscenia_value_t* argv,
                                        proscenia_value_t* out_result, proscenia_error_buf_t*) {
    if (out_result && argc == 1 && argv[0].kind == PROSCENIA_VAL_I32) {
        out_result->kind = PROSCENIA_VAL_I32;
        out_result->as.i32 = argv[0].as.i32 * 3;
    }
    return PROSCENIA_SCRIPT_OK;
}

void dummy_native_icall() {}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <libmono_stub.{dylib,so}>\n", argv[0]);
        return 2;
    }
    const char* stub_path = argv[1];
    const auto* desc = proscenia_mono_backend_descriptor();
    check(desc != nullptr, "descriptor non-null");
    check((desc->capabilities & PROSCENIA_SCRIPT_CAP_NO_JIT) == 0u,
          "mono-jit must not advertise CAP_NO_JIT");
    check((desc->capabilities & PROSCENIA_SCRIPT_CAP_CIL_ASSEMBLIES) != 0u,
          "mono-jit advertises CIL assemblies");

    proscenia_mono_set_library_path(stub_path);

    // 1. forbid_jit = 1 must return PROSCENIA_SCRIPT_ERR_JIT_FORBIDDEN cleanly.
    {
        char err_buf[256] = {};
        proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
        proscenia_script_host_t* host = nullptr;
        check(desc->create_host(&host, &err) == PROSCENIA_SCRIPT_OK, "create_host forbid");
        proscenia_script_host_config_t cfg{};
        cfg.abi_version = PROSCENIA_SCRIPT_ABI_VERSION;
        cfg.struct_size = sizeof(cfg);
        cfg.forbid_jit = 1u;
        check(host->vtable->init(host, &cfg, &err) == PROSCENIA_SCRIPT_ERR_JIT_FORBIDDEN,
              "forbid_jit=1 rejected with JIT_FORBIDDEN");
        host->vtable->destroy(host);
    }

    // 2. Full lifecycle with forbid_jit = 0 against Unity-Mono stub.
    char err_buf[256] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    proscenia_script_host_t* host = nullptr;
    check(desc->create_host(&host, &err) == PROSCENIA_SCRIPT_OK, "create_host allow");

    proscenia_script_host_config_t cfg{};
    cfg.abi_version = PROSCENIA_SCRIPT_ABI_VERSION;
    cfg.struct_size = sizeof(cfg);
    cfg.forbid_jit = 0u;
    cfg.managed_dir_utf8 = "/tmp";
    check(host->vtable->init(host, &cfg, &err) == PROSCENIA_SCRIPT_OK, "mono init ok");
    check(proscenia_mono_is_unity_fork() == 1, "Unity-Mono fork hooks detected");

    proscenia_vm_assembly_t asm_h = 0;
    const uint8_t fake_pe[4] = {'M', 'Z', 0, 0};
    check(host->vtable->load_assembly_bytes(host, "TestAsm", fake_pe, sizeof(fake_pe), &asm_h,
                                            &err) == PROSCENIA_SCRIPT_OK &&
              asm_h != 0,
          "load_assembly_bytes");

    proscenia_vm_class_t cls_h = 0;
    check(host->vtable->find_class(host, asm_h, "TestNs", "Widget", &cls_h) ==
                  PROSCENIA_SCRIPT_OK &&
              cls_h != 0,
          "find_class");

    proscenia_vm_object_t obj_h = 0;
    check(host->vtable->create_object(host, cls_h, &obj_h, &err) == PROSCENIA_SCRIPT_OK &&
              obj_h != 0,
          "create_object");

    void* sentinel = reinterpret_cast<void*>(0x12345678ULL);
    check(host->vtable->set_field_ptr(host, obj_h, "m_CachedPtr", sentinel) == PROSCENIA_SCRIPT_OK,
          "set_field_ptr");
    void* got_ptr = nullptr;
    check(host->vtable->get_field_ptr(host, obj_h, "m_CachedPtr", &got_ptr) ==
                  PROSCENIA_SCRIPT_OK &&
              got_ptr == sentinel,
          "get_field_ptr round-trip");

    proscenia_vm_object_t str_h = 0;
    const char* title = "Proscenia Unity-Mono";
    check(host->vtable->create_string(host, {title, std::strlen(title)}, &str_h, &err) ==
              PROSCENIA_SCRIPT_OK,
          "create_string");
    check(host->vtable->set_field_object(host, obj_h, "m_Title", str_h) == PROSCENIA_SCRIPT_OK,
          "set_field_object");

    char str_buf[64] = {};
    size_t str_len = 0;
    check(host->vtable->read_string_utf8(host, str_h, str_buf, sizeof(str_buf), &str_len) ==
                  PROSCENIA_SCRIPT_OK &&
              str_len == std::strlen(title) && std::memcmp(str_buf, title, str_len) == 0,
          "read_string_utf8 round-trip");

    // Arrays: byte[], float[], string[], object[]
    const uint8_t bytes_in[4] = {1, 2, 3, 4};
    proscenia_vm_object_t barr = 0;
    check(host->vtable->create_byte_array(host, bytes_in, 4, &barr, &err) == PROSCENIA_SCRIPT_OK,
          "create_byte_array");
    const void* arr_ptr = nullptr;
    size_t arr_len = 0, elem_sz = 0;
    check(host->vtable->get_array_data(host, barr, &arr_ptr, &arr_len, &elem_sz) ==
                  PROSCENIA_SCRIPT_OK &&
              arr_len == 4 && elem_sz == 1 && std::memcmp(arr_ptr, bytes_in, 4) == 0,
          "get_array_data(byte[])");

    proscenia_vm_object_t farr = 0;
    check(host->vtable->create_float_array(host, 2, &farr, &err) == PROSCENIA_SCRIPT_OK,
          "create_float_array");
    const float floats[2] = {1.5f, 3.25f};
    check(host->vtable->write_array_data(host, farr, 0, floats, sizeof(floats)) ==
              PROSCENIA_SCRIPT_OK,
          "write_array_data(float[])");
    check(host->vtable->get_array_data(host, farr, &arr_ptr, &arr_len, &elem_sz) ==
                  PROSCENIA_SCRIPT_OK &&
              arr_len == 2 && elem_sz == 4 && std::memcmp(arr_ptr, floats, sizeof(floats)) == 0,
          "get_array_data(float[])");

    proscenia_utf8_view_t views[2] = {{"hi", 2}, {"mono", 4}};
    proscenia_vm_object_t sarr = 0;
    check(host->vtable->create_string_array(host, views, 2, &sarr, &err) == PROSCENIA_SCRIPT_OK,
          "create_string_array");
    proscenia_vm_object_t oarr = 0;
    check(host->vtable->create_object_array(host, cls_h, &obj_h, 1, &oarr, &err) ==
              PROSCENIA_SCRIPT_OK,
          "create_object_array");

    // GC handle round-trip
    proscenia_vm_gc_handle_t gh = 0;
    check(host->vtable->retain_handle(host, obj_h, 0, &gh) == PROSCENIA_SCRIPT_OK && gh != 0,
          "retain_handle");
    proscenia_vm_object_t resolved = 0;
    check(host->vtable->resolve_handle(host, gh, &resolved) == PROSCENIA_SCRIPT_OK &&
              resolved == obj_h,
          "resolve_handle");
    void* gc_ptr = nullptr;
    check(host->vtable->get_gc_handle_intptr(host, gh, &gc_ptr) == PROSCENIA_SCRIPT_OK &&
              gc_ptr != nullptr,
          "get_gc_handle_intptr");
    check(host->vtable->release_handle(host, gh) == PROSCENIA_SCRIPT_OK, "release_handle");

    // Invoke method Add(19, 23) -> 42
    proscenia_vm_method_t add_m = 0;
    check(host->vtable->find_method(host, cls_h, "Add", 2, &add_m) == PROSCENIA_SCRIPT_OK,
          "find_method(Add)");
    proscenia_value_t args[2] = {};
    args[0].kind = PROSCENIA_VAL_I32;
    args[0].as.i32 = 19;
    args[1].kind = PROSCENIA_VAL_I32;
    args[1].as.i32 = 23;
    proscenia_value_t res{};
    check(host->vtable->invoke_method(host, add_m, obj_h, 2, args, &res, &err) ==
                  PROSCENIA_SCRIPT_OK &&
              res.kind == PROSCENIA_VAL_I32 && res.as.i32 == 42,
          "invoke_method(Add)");

    // Serializable fields + typed field read/write
    proscenia_field_desc_t fields[4] = {};
    size_t fcount = 0;
    check(host->vtable->get_serializable_fields(host, cls_h, fields, 4, &fcount) ==
                  PROSCENIA_SCRIPT_OK &&
              fcount == 2,
          "get_serializable_fields");

    // Managed & native icall registration (including real libffi closure dispatch).
    check(host->vtable->register_icall(host, "TestNs.Widget::Triple", test_icall_fn, nullptr) ==
              PROSCENIA_SCRIPT_OK,
          "register_icall");
    proscenia_value_t ic_arg{};
    ic_arg.kind = PROSCENIA_VAL_I32;
    ic_arg.as.i32 = 14;
    proscenia_value_t ic_res{};
    check(host->vtable->invoke_icall(host, "TestNs.Widget::Triple", 1, &ic_arg, &ic_res, &err) ==
                  PROSCENIA_SCRIPT_OK &&
              ic_res.as.i32 == 42,
          "invoke_icall");
    int expected_icall_invokes = 1;
#if defined(PROSCENIA_HAS_LIBFFI)
    void* stub_dl = ::dlopen(stub_path, RTLD_NOW | RTLD_LOCAL);
    check(stub_dl != nullptr, "dlopen stub for ffi callback verify");
    using CallIcallFn = int32_t (*)(const char*, int32_t);
    auto call_fn =
        reinterpret_cast<CallIcallFn>(::dlsym(stub_dl, "proscenia_mono_stub_call_icall_i32"));
    check(call_fn != nullptr, "dlsym proscenia_mono_stub_call_icall_i32");
    check(call_fn("TestNs.Widget::Triple", 14) == 42, "libffi closure icall Triple(14)==42");
    ::dlclose(stub_dl);
    expected_icall_invokes = 2;
#endif
    check(proscenia_mono_register_native_icall("Test::Native",
                                               reinterpret_cast<const void*>(&dummy_native_icall)) ==
              0,
          "register_native_icall");

    check(host->vtable->collect_garbage(host, 1) == PROSCENIA_SCRIPT_OK, "collect_garbage");
    proscenia_script_stats_t stats{};
    check(host->vtable->get_stats(host, &stats) == PROSCENIA_SCRIPT_OK &&
              stats.method_invokes == 1 &&
              stats.icall_invokes == static_cast<uint64_t>(expected_icall_invokes) &&
              stats.gc_collections == 1 && stats.loaded_assemblies == 1 &&
              stats.managed_heap_bytes == 4096,
          "get_stats");

    check(host->vtable->shutdown(host) == PROSCENIA_SCRIPT_OK, "shutdown");
    host->vtable->destroy(host);
    std::printf("PASS: mono_backend (%d checks)\n", g_checks);
    return 0;
}
