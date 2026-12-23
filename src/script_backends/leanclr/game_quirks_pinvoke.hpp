#pragma once

#include "leanclr_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

// Registers isolated game-specific P/Invoke shims (e.g. aokanaproc / PlatformApi::InitAspect)
// outside the core BCL/Win32 bindings in leanclr_backend.cpp.
void proscenia_leanclr_set_game_quirks_media(proscenia_image_decode_fn image_decoder,
                                             const proscenia_opus_decoder_ops_t* opus_ops);
void proscenia_leanclr_register_game_quirks(proscenia_image_decode_fn image_decoder,
                                            const proscenia_opus_decoder_ops_t* opus_ops);

#ifdef __cplusplus
}
#endif
