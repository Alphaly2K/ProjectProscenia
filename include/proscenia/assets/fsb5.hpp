#pragma once

#include "proscenia/core/result.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace proscenia {

enum class Fsb5Mode : uint32_t {
    Unknown = 0,
    Pcm8 = 1,
    Pcm16 = 2,
    Pcm24 = 3,
    Pcm32 = 4,
    PcmFloat = 5,
    GcAdpcm = 6,
    ImaAdpcm = 7,
    Vag = 8,
    Hevag = 9,
    Xma = 10,
    Mpeg = 11,
    Celt = 12,
    At9 = 13,
    Xwma = 14,
    Vorbis = 15,
};

struct Fsb5Sample {
    std::string name;
    uint32_t frequency = 0;
    uint32_t channels = 0;
    uint64_t samples = 0;
    uint64_t data_offset = 0; // Relative to start of FSB5 sample data section.
    uint64_t data_size = 0;
    uint32_t vorbis_crc32 = 0;
    bool has_vorbis_meta = false;
};

struct Fsb5Bank {
    uint32_t version = 0; // 0 or 1
    Fsb5Mode mode = Fsb5Mode::Unknown;
    uint64_t data_section_offset = 0;
    uint32_t data_section_size = 0;
    std::vector<Fsb5Sample> samples;

    [[nodiscard]] static Result<Fsb5Bank> parse(std::span<const uint8_t> bytes);
    [[nodiscard]] const char* mode_name() const noexcept;
};

} // namespace proscenia
