#ifndef UNITAS_LEANCLR_BACKEND_H
#define UNITAS_LEANCLR_BACKEND_H

#include "unitas/script_abi/unitas_script_host.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * LeanCLR (mono-full) scripting backend adapter.
 * Links ONLY unitas_script_abi + leanclr (zero dependency on unitas_engine).
 */
const unitas_script_backend_descriptor_t *unitas_leanclr_backend_descriptor(void);

/* Optional host-provided encoded image decoder (PNG/JPEG/WebP -> RGBA8) for native plugin
 * compatibility shims (e.g. decodewebp). Writes top-down rows at `out_buf + y * stride`
 * (supports negative stride for bottom-up buffers). Passing out_buf == NULL queries w/h only.
 * Returns 1 on success, 0 on failure. */
typedef int (*unitas_image_decode_fn)(
    const uint8_t *raw_data,
    size_t raw_len,
    uint8_t *out_buf,
    int32_t out_len,
    int32_t stride,
    int32_t *out_w,
    int32_t *out_h
);
void unitas_leanclr_set_image_decoder(unitas_image_decode_fn fn);

#ifdef __cplusplus
}
#endif

#endif /* UNITAS_LEANCLR_BACKEND_H */
