#ifndef PROSCENIA_IL2CPP_WIRE_BACKEND_H
#define PROSCENIA_IL2CPP_WIRE_BACKEND_H

#include "proscenia/script_abi/proscenia_script_host.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Cross-platform, pure No-JIT interpreted Win64 IL2CPP script host backend.
 *
 * Drives Windows 64-bit GameAssembly.dll through an optionally loaded
 * libwire_dllhost.{dylib,so} interpreter (zero RWX/MAP_JIT; portable across
 * macOS/iOS/Android/Linux arm64 and x86_64).
 */
const proscenia_script_backend_descriptor_t *proscenia_il2cpp_wire_backend_descriptor(void);

/*
 * Optionally override the libwire_dllhost.{dylib,so} path used by subsequent
 * il2cpp-wire host initializations. Pass NULL or "" to revert to environment
 * (PROSCENIA_WIRE_DLLHOST_LIB) / default discovery.
 */
void proscenia_il2cpp_wire_set_library_path(const char *wire_dllhost_lib_utf8);

#ifdef __cplusplus
}
#endif

#endif /* PROSCENIA_IL2CPP_WIRE_BACKEND_H */
