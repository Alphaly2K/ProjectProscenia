#include "texture_decoder_ext.hpp"

#define BCDEC_IMPLEMENTATION
#include "bcdec.h"

namespace proscenia::detail {

void decode_bc7_block_ext(const uint8_t* compressed_block, uint8_t out_rgba[16][4]) noexcept {
    bcdec_bc7(compressed_block, out_rgba, 16);
}

} // namespace proscenia::detail
