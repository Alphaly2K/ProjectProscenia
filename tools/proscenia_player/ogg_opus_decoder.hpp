#pragma once

#include <cstdint>

namespace proscenia {

// Opaque Ogg Opus decoder handle (implemented when PROSCENIA_HAS_OPUS=1).
// Pure C-style API matching the generic load / info / read / seek / free contract.
void* ogg_opus_load(const uint8_t* data, int32_t len);
int32_t ogg_opus_info(void* handle, int32_t* out_samples, int32_t* out_freq, int32_t* out_channels);
int32_t ogg_opus_read(void* handle, float* out_pcm, int32_t max_samples);
int32_t ogg_opus_seek(void* handle, int32_t sample_pos);
void ogg_opus_free(void* handle);

} // namespace proscenia
