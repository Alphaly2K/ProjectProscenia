#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace proscenia {

// Cross-platform image encode/decode backed by vendored stb_image.h / stb_image_write.h.
bool encode_rgba8_png(const uint8_t* rgba, uint32_t w, uint32_t h, bool bottom_up,
                      std::vector<uint8_t>& out_bytes);
bool encode_rgba8_jpg(const uint8_t* rgba, uint32_t w, uint32_t h, bool bottom_up, int32_t quality,
                      std::vector<uint8_t>& out_bytes);
bool decode_image_rgba8(const uint8_t* raw_data, size_t raw_len, uint32_t& out_w, uint32_t& out_h,
                        std::vector<uint8_t>& out_rgba);
int decode_image_rgba8_strided(const uint8_t* raw_data, size_t raw_len, uint8_t* out_buf,
                               int32_t out_len, int32_t stride, int32_t* out_w, int32_t* out_h);
bool save_rgba8_png_file(const std::string& path, uint32_t w, uint32_t h,
                         const std::vector<uint8_t>& rgba);

} // namespace proscenia
