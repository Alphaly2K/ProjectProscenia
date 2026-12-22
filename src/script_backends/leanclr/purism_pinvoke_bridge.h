#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Registers all 43 Live2D Cubism Core v5 ABI symbols backed by MIT PurismCore v5
// into LeanCLR's P/Invoke table. Call after leanclr_initialize_runtime().
void proscenia_leanclr_register_purism_pinvokes(void);

#ifdef __cplusplus
}
#endif
