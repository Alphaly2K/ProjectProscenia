#ifndef PROSCENIA_MONO_BACKEND_H
#define PROSCENIA_MONO_BACKEND_H

#include "proscenia/platform/steamworks_provider.h"
#include "proscenia/script_abi/proscenia_script_host.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Dynamically loaded MonoJIT backend adapter targeting the open-source
 * Unity-Technologies/mono fork (`libmonobdwgc-2.0.{dylib,so}`) exclusively.
 *
 * Strictly obeys CONSTRAINTS.md:
 *  - Links ONLY proscenia_script_abi (+ dlopen); zero engine headers or linkage.
 *  - Returns PROSCENIA_SCRIPT_ERR_JIT_FORBIDDEN immediately when forbid_jit != 0
 *    or on no-JIT platforms (iOS / Emscripten).
 *  - All managed objects cross the C11 boundary as opaque uint64_t handles.
 */
const proscenia_script_backend_descriptor_t *proscenia_mono_backend_descriptor(void);

/* Optional override for Unity-Mono `libmonobdwgc-2.0` path used by subsequent
 * mono host initializations. Pass NULL or "" to revert to environment variables
 * (PROSCENIA_UNITY_MONO_LIB / PROSCENIA_MONO_LIB) and default search paths. */
void proscenia_mono_set_library_path(const char *mono_lib_utf8);

/* Optional direct native C internal-call registration forwarded to
 * mono_add_internal_call. Safe to call after init; returns 0 on success. */
int proscenia_mono_register_native_icall(const char *signature_utf8, const void *native_fn_ptr);

/* Pure-C media callbacks mirrored from the host for P/Invoke shims (WebP/Opus). */
typedef int32_t (*proscenia_mono_image_decode_fn)(const uint8_t *raw, size_t raw_len,
                                                  uint8_t *out_rgba, int32_t out_len,
                                                  int32_t stride, int32_t *out_w,
                                                  int32_t *out_h);

typedef struct proscenia_mono_opus_ops {
    void *(*load)(const uint8_t *data, int32_t len);
    int32_t (*info)(void *handle, int32_t *out_samples, int32_t *out_freq, int32_t *out_ch);
    int32_t (*read)(void *handle, float *pcm, int32_t max_samples);
    int32_t (*seek)(void *handle, int32_t pos);
    void (*free_handle)(void *handle);
} proscenia_mono_opus_ops_t;

void proscenia_mono_set_image_decoder(proscenia_mono_image_decode_fn fn);
void proscenia_mono_set_opus_decoder(const proscenia_mono_opus_ops_t *ops);

/* Optional host-provided Steamworks backend (e.g. macOS runtime libsteam_api.dylib loader).
 * dylib_path_utf8 (optional) enables DLL-level fallback for unbridged flat-C exports.
 * Pass provider=NULL to detach. */
void proscenia_mono_set_steamworks_provider(const proscenia_steamworks_provider_t *provider,
                                            const char *dylib_path_utf8);

/* Returns 1 if the currently loaded Mono runtime exposes Unity-Technologies/mono
 * fork extension symbols (e.g. mono_unity_domain_set_config / mono_unity_jit_cleanup). */
int proscenia_mono_is_unity_fork(void);

#ifdef __cplusplus
}
#endif

#endif /* PROSCENIA_MONO_BACKEND_H */
