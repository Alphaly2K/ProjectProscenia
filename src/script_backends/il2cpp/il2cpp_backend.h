#ifndef PROSCENIA_IL2CPP_BACKEND_H
#define PROSCENIA_IL2CPP_BACKEND_H

#include "proscenia/script_abi/proscenia_script_host.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Native IL2CPP script host backend implementing the pure C11 Proscenia script ABI.
 * Loads the target game's GameAssembly.{dylib,so} dynamically at runtime via dlopen/dlsym
 * and dispatches Unity icalls through compile-time AOT static trampoline pools (zero JIT).
 */
const proscenia_script_backend_descriptor_t *proscenia_il2cpp_backend_descriptor(void);

#ifdef __cplusplus
}
#endif

#endif /* PROSCENIA_IL2CPP_BACKEND_H */
