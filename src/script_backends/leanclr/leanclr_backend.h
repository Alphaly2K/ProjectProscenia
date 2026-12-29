#ifndef PROSCENIA_LEANCLR_BACKEND_H
#define PROSCENIA_LEANCLR_BACKEND_H

#include "proscenia/platform/steamworks_provider.h"
#include "proscenia/script_abi/proscenia_script_host.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * LeanCLR (mono-full) scripting backend adapter.
 * Links ONLY proscenia_script_abi + leanclr (zero dependency on proscenia_engine).
 */
const proscenia_script_backend_descriptor_t *proscenia_leanclr_backend_descriptor(void);

/* Optional host-provided encoded image decoder (PNG/JPEG/WebP -> RGBA8) for native plugin
 * compatibility shims (e.g. decodewebp). Writes top-down rows at `out_buf + y * stride`
 * (supports negative stride for bottom-up buffers). Passing out_buf == NULL queries w/h only.
 * Returns 1 on success, 0 on failure. */
typedef int (*proscenia_image_decode_fn)(
    const uint8_t *raw_data,
    size_t raw_len,
    uint8_t *out_buf,
    int32_t out_len,
    int32_t stride,
    int32_t *out_w,
    int32_t *out_h
);
void proscenia_leanclr_set_image_decoder(proscenia_image_decode_fn fn);

/* Optional host-provided Opus stream decoder for native plugin compatibility shims
 * (e.g. opdec_load / opdec_info / opdec_read / opdec_seek / opdec_free). */
typedef struct proscenia_opus_decoder_ops {
    void *(*load)(const uint8_t *data, int32_t len);
    int32_t (*info)(void *handle, int32_t *out_samples, int32_t *out_freq, int32_t *out_channels);
    int32_t (*read)(void *handle, float *out_pcm, int32_t max_samples);
    int32_t (*seek)(void *handle, int32_t sample_pos);
    void (*free_handle)(void *handle);
} proscenia_opus_decoder_ops_t;
void proscenia_leanclr_set_opus_decoder(const proscenia_opus_decoder_ops_t *ops);

/* Optional host-provided Steamworks backend (e.g. macOS runtime libsteam_api.dylib loader
 * or a future authenticated provider). Pass NULL to detach and report unavailable honestly. */
void proscenia_leanclr_set_steamworks_provider(const proscenia_steamworks_provider_t *provider);

/* Optional host-provided log sink for LeanCLR messages (level: 0=Debug, 1=Info, 2=Warning,
 * 3=Error, 4=Fatal). Pass NULL to restore default stderr logging. */
typedef void (*proscenia_leanclr_log_fn)(int32_t level, const char *message_utf8);
void proscenia_leanclr_set_log_callback(proscenia_leanclr_log_fn fn);

/* Optional dlopen-backed Win64 DLL fallback host powered by wire (no-JIT PE32+ interpreter).
 * `sig_desc`: "<ret><arg0><arg1>..." where ret in {v,b,i,q,f,d,S} and args in
 * {b,i,q,f,d,s,<i,<q,>i,>q,=i,=q} (s/S = UTF-8 C-string, b = 1-byte bool).
 * Disabled by default; returns 0 on success. */
int proscenia_leanclr_enable_wire_dllhost(const char *dylib_path, const char *dll_dir);
int proscenia_leanclr_register_wire_dll_export(const char *pinvoke_key, const char *dll_name,
                                               const char *export_name, const char *sig_desc);
void proscenia_leanclr_shutdown_wire_dllhost(void);

/* Optional dynamic LeanAOT module loader (active only when forbid_jit == 0 on platforms
 * allowing dynamic code loading; skipped strictly when forbid_jit == 1 / iOS / Emscripten).
 * Pass NULL or "" to clear an explicit override and revert to auto-discovery of
 * `<managed_dir>/proscenia_leanaot.{dylib,so}`. */
int proscenia_leanclr_set_aot_module_path(const char *dylib_path);
int proscenia_leanclr_is_aot_loaded(void);

#ifdef __cplusplus
}
#endif

#endif /* PROSCENIA_LEANCLR_BACKEND_H */
