#include "proscenia/video/video_decoder.hpp"

namespace proscenia {

bool VideoDecoder::is_available() noexcept { return false; }

std::unique_ptr<VideoDecoder> VideoDecoder::create() { return nullptr; }

} // namespace proscenia
