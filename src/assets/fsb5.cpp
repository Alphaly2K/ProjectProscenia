#include "proscenia/assets/fsb5.hpp"

#include "proscenia/assets/binary_reader.hpp"

namespace proscenia {

namespace {

uint32_t fsb5_frequency_from_code(uint32_t code) noexcept {
    switch (code) {
        case 1: return 8000u;
        case 2: return 11000u;
        case 3: return 11025u;
        case 4: return 16000u;
        case 5: return 22050u;
        case 6: return 24000u;
        case 7: return 32000u;
        case 8: return 44100u;
        case 9: return 48000u;
        case 10: return 96000u;
        default: return 0u;
    }
}

} // namespace

const char* Fsb5Bank::mode_name() const noexcept {
    switch (mode) {
        case Fsb5Mode::Pcm8: return "PCM8";
        case Fsb5Mode::Pcm16: return "PCM16";
        case Fsb5Mode::Pcm24: return "PCM24";
        case Fsb5Mode::Pcm32: return "PCM32";
        case Fsb5Mode::PcmFloat: return "PCMFloat";
        case Fsb5Mode::GcAdpcm: return "GCADPCM";
        case Fsb5Mode::ImaAdpcm: return "IMAADPCM";
        case Fsb5Mode::Vag: return "VAG";
        case Fsb5Mode::Hevag: return "HEVAG";
        case Fsb5Mode::Xma: return "XMA";
        case Fsb5Mode::Mpeg: return "MPEG";
        case Fsb5Mode::Celt: return "CELT";
        case Fsb5Mode::At9: return "AT9";
        case Fsb5Mode::Xwma: return "XWMA";
        case Fsb5Mode::Vorbis: return "Vorbis";
        case Fsb5Mode::Unknown: return "Unknown";
    }
    return "Unknown";
}

Result<Fsb5Bank> Fsb5Bank::parse(std::span<const uint8_t> bytes) {
    // Public FSB5 header layout: magic "FSB5", version (0 or 1), numSamples,
    // sampleHeadersSize, nameTableSize, dataSize, mode, zero/flags, hash, dummy.
    BinaryReader r(bytes, ByteOrder::Little);
    auto magic = r.read_bytes(4);
    if (!magic || magic.value()[0] != 'F' || magic.value()[1] != 'S' || magic.value()[2] != 'B' ||
        magic.value()[3] != '5') {
        return Result<Fsb5Bank>::fail(ErrorCode::FormatError, "Invalid FSB5 magic");
    }

    auto ver_r = r.read_u32();
    auto num_samples_r = r.read_u32();
    auto sample_hdr_sz_r = r.read_u32();
    auto name_tbl_sz_r = r.read_u32();
    auto data_sz_r = r.read_u32();
    auto mode_r = r.read_u32();
    if (!ver_r || !num_samples_r || !sample_hdr_sz_r || !name_tbl_sz_r || !data_sz_r || !mode_r) {
        return Result<Fsb5Bank>::fail(ErrorCode::FormatError, "Truncated FSB5 header");
    }

    const uint32_t header_size = ver_r.value() == 0 ? 64u : 60u;
    if (ver_r.value() > 1u) {
        return Result<Fsb5Bank>::fail(ErrorCode::Unsupported,
                                      "Unsupported FSB5 version: " + std::to_string(ver_r.value()));
    }
    const uint64_t name_table_off = static_cast<uint64_t>(header_size) + sample_hdr_sz_r.value();
    const uint64_t data_off = name_table_off + name_tbl_sz_r.value();
    if (data_off > bytes.size()) {
        return Result<Fsb5Bank>::fail(ErrorCode::FormatError,
                                      "FSB5 header tables exceed buffer bounds");
    }

    Fsb5Bank bank{};
    bank.version = ver_r.value();
    bank.mode = static_cast<Fsb5Mode>(mode_r.value());
    bank.data_section_offset = data_off;
    bank.data_section_size = data_sz_r.value();

    if (num_samples_r.value() > 100000u) {
        return Result<Fsb5Bank>::fail(ErrorCode::FormatError, "FSB5 sample count exceeds limit");
    }

    if (auto s = r.seek(header_size); !s) {
        return Result<Fsb5Bank>::fail(s.error().code, s.error().message);
    }

    bank.samples.reserve(num_samples_r.value());
    for (uint32_t i = 0; i < num_samples_r.value(); ++i) {
        auto meta_r = r.read_u64();
        if (!meta_r) {
            return Result<Fsb5Bank>::fail(meta_r.error().code, meta_r.error().message);
        }
        const uint64_t meta = meta_r.value();
        bool has_next_chunk = (meta & 1u) != 0;
        const uint32_t freq_code = static_cast<uint32_t>((meta >> 1u) & 0xFu);
        const uint32_t channels = static_cast<uint32_t>(((meta >> 5u) & 0x1u) + 1u);
        const uint64_t raw_offset = (meta >> 6u) & 0x0FFFFFFFULL;
        const uint64_t samples = (meta >> 34u) & 0x3FFFFFFFULL;

        Fsb5Sample sample{};
        sample.frequency = fsb5_frequency_from_code(freq_code);
        sample.channels = channels;
        sample.data_offset = raw_offset * 16u;
        sample.samples = samples;

        while (has_next_chunk) {
            auto ch_hdr_r = r.read_u32();
            if (!ch_hdr_r) {
                return Result<Fsb5Bank>::fail(ch_hdr_r.error().code, ch_hdr_r.error().message);
            }
            const uint32_t ch_hdr = ch_hdr_r.value();
            has_next_chunk = (ch_hdr & 1u) != 0;
            const uint32_t chunk_len = (ch_hdr >> 1u) & 0x00FFFFFFu;
            const uint32_t chunk_type = (ch_hdr >> 25u) & 0x7Fu;
            auto chunk_bytes_r = r.read_bytes(chunk_len);
            if (!chunk_bytes_r) {
                return Result<Fsb5Bank>::fail(chunk_bytes_r.error().code,
                                              chunk_bytes_r.error().message);
            }
            const auto cb = chunk_bytes_r.value();
            if (chunk_type == 1u && cb.size() >= 4u) { // CHANNELS
                sample.channels = cb[0];
            } else if (chunk_type == 2u && cb.size() >= 4u) { // FREQUENCY
                BinaryReader cr(cb, ByteOrder::Little);
                if (auto f = cr.read_u32(); f) {
                    sample.frequency = f.value();
                }
            } else if (chunk_type == 11u && cb.size() >= 4u) { // VORBISDATA (crc32 + seek table)
                BinaryReader cr(cb, ByteOrder::Little);
                if (auto crc = cr.read_u32(); crc) {
                    sample.vorbis_crc32 = crc.value();
                    sample.has_vorbis_meta = true;
                }
            }
        }
        bank.samples.push_back(std::move(sample));
    }

    // Compute per-sample byte lengths from consecutive offsets.
    for (size_t i = 0; i < bank.samples.size(); ++i) {
        const uint64_t next_off = (i + 1u < bank.samples.size())
                                      ? bank.samples[i + 1u].data_offset
                                      : static_cast<uint64_t>(bank.data_section_size);
        if (next_off >= bank.samples[i].data_offset) {
            bank.samples[i].data_size = next_off - bank.samples[i].data_offset;
        }
    }

    // Parse optional name table (array of u32 offsets relative to name_table_off).
    if (name_tbl_sz_r.value() >= bank.samples.size() * 4u) {
        for (size_t i = 0; i < bank.samples.size(); ++i) {
            if (auto s = r.seek(static_cast<size_t>(name_table_off + i * 4u)); !s) {
                break;
            }
            auto rel_r = r.read_u32();
            if (!rel_r) break;
            const uint64_t str_off = name_table_off + rel_r.value();
            if (str_off >= bytes.size()) continue;
            if (auto s = r.seek(static_cast<size_t>(str_off)); !s) continue;
            if (auto nm = r.read_cstring(512u); nm) {
                bank.samples[i].name = nm.value();
            }
        }
    }

    return Result<Fsb5Bank>::ok(std::move(bank));
}

} // namespace proscenia
