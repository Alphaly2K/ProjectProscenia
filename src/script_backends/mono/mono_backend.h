#ifndef PROSCENIA_MONO_BACKEND_H
#define PROSCENIA_MONO_BACKEND_H

#include "proscenia/script_abi/proscenia_script_host.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Dynamically loaded MonoJIT backend adapter targeting the open-source
 * Unity-Technologies/mono fork (`libmonobdwgc-2.0.{dylib,so}`) first, with
 * transparent fallback to upstream Mono (`libmonosgen-2.0.{dylib,so}`).
 *
 * Strictly obeys CONSTRAINTS.md:
 *  - Links ONLY proscenia_script_abi (+ dlopen); zero engine headers or linkage.
 *  - Returns PROSCENIA_SCRIPT_ERR_JIT_FORBIDDEN immediately when forbid_jit != 0
 *    or on no-JIT platforms (iOS / Emscripten).
 *  - All managed objects cross the C11 boundary as opaque uint64_t handles.
 */
const proscenia_script_backend_descriptor_t *proscenia_mono_backend_descriptor(void);

/* Optional override for libmonobdwgc-2.0 / libmonosgen-2.0 path used by subsequent
 * mono host initializations. Pass NULL or "" to revert to environment variables
 * (PROSCENIA_UNITY_MONO_LIB / PROSCENIA_MONO_LIB) and default search paths. */
void proscenia_mono_set_library_path(const char *mono_lib_utf8);

/* Optional direct native C internal-call registration forwarded to
 * mono_add_internal_call. Safe to call after init; returns 0 on success. */
int proscenia_mono_register_native_icall(const char *signature_utf8, const void *native_fn_ptr);

/* Returns 1 if the currently loaded Mono runtime exposes Unity-Technologies/mono
 * fork extension symbols (e.g. mono_unity_domain_set_config / mono_unity_jit_cleanup). */
int proscenia_mono_is_unity_fork(void);

#ifdef __cplusplus
}
#endif

#endif /* PROSCENIA_MONO_BACKEND_H */
