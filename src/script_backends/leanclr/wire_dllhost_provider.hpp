#pragma once

#include <cstddef>
#include <cstdint>

namespace proscenia {

// Optional dlopen-backed Win64 DLL fallback host using wire's no-JIT interpreter.
// Strictly confined to the LeanCLR script backend; proscenia_engine never links or references it.
//
// `sig_desc` format: "<ret><arg0><arg1>..."
//   ret: 'v' (void), 'i' (i32/u32), 'q' (i64/u64/ptr), 'f' (f32 in XMM0), 'd' (f64 in XMM0)
//   arg: 'i' (i32/u32), 'q' (i64/u64/ptr), 'f' (f32), 'd' (f64),
//        '<' (const uint8_t* ptr followed immediately by 'i'/'q' byte length, copied in),
//        '>' (uint8_t* out ptr followed immediately by 'i'/'q' byte length, copied out),
//        '=' (uint8_t* inout ptr followed immediately by 'i'/'q' byte length, copied both ways)
int wire_dllhost_enable(const char* dylib_path, const char* dll_dir);
void wire_dllhost_set_forbid_jit(bool forbid);
void wire_dllhost_shutdown();
int wire_dllhost_register_pinvoke(const char* pinvoke_key, const char* dll_name,
                                  const char* export_name, const char* sig_desc);

} // namespace proscenia
