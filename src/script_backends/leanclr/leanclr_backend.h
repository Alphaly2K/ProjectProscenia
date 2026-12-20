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

#ifdef __cplusplus
}
#endif

#endif /* UNITAS_LEANCLR_BACKEND_H */
