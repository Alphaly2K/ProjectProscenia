#include "proscenia/assets/fsb5_vorbis_ogg.hpp"

#include <array>
#include <cstring>

namespace proscenia {

namespace {

// Standard Ogg CRC32 (polynomial 0x04C11DB7, MSB-first, init=0, no final xor).
uint32_t ogg_crc32(std::span<const uint8_t> data) noexcept {
    static const std::array<uint32_t, 256> kTable = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256u; ++i) {
            uint32_t r = i << 24u;
            for (int b = 0; b < 8; ++b) {
                r = (r & 0x80000000u) ? ((r << 1u) ^ 0x04C11DB7u) : (r << 1u);
            }
            t[i] = r;
        }
        return t;
    }();
    uint32_t crc = 0u;
    for (uint8_t byte : data) {
        crc = (crc << 8u) ^ kTable[((crc >> 24u) ^ byte) & 0xFFu];
    }
    return crc;
}

void push_u32_le(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}

void push_u64_le(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}

void append_ogg_page(std::vector<uint8_t>& out, uint8_t header_type, uint64_t granule_pos,
                     uint32_t serial_no, uint32_t page_seq,
                     const std::vector<std::span<const uint8_t>>& packets) {
    std::vector<uint8_t> lacing;
    size_t body_size = 0;
    for (const auto& pkt : packets) {
        size_t rem = pkt.size();
        while (rem >= 255u) {
            lacing.push_back(255u);
            rem -= 255u;
        }
        lacing.push_back(static_cast<uint8_t>(rem));
        body_size += pkt.size();
    }

    const size_t page_start = out.size();
    out.reserve(page_start + 27u + lacing.size() + body_size);
    out.insert(out.end(), {'O', 'g', 'g', 'S'});
    out.push_back(0u); // version
    out.push_back(header_type);
    push_u64_le(out, granule_pos);
    push_u32_le(out, serial_no);
    push_u32_le(out, page_seq);
    const size_t crc_off = out.size();
    push_u32_le(out, 0u); // CRC placeholder
    out.push_back(static_cast<uint8_t>(lacing.size()));
    out.insert(out.end(), lacing.begin(), lacing.end());
    for (const auto& pkt : packets) {
        out.insert(out.end(), pkt.begin(), pkt.end());
    }
    const uint32_t crc =
        ogg_crc32(std::span<const uint8_t>(out.data() + page_start, out.size() - page_start));
    for (int i = 0; i < 4; ++i) {
        out[crc_off + static_cast<size_t>(i)] = static_cast<uint8_t>((crc >> (i * 8)) & 0xFFu);
    }
}

std::vector<uint8_t> build_ident_packet(uint32_t channels, uint32_t sample_rate,
                                        uint8_t bs_short_log2, uint8_t bs_long_log2) {
    std::vector<uint8_t> pkt;
    pkt.reserve(30u);
    pkt.push_back(0x01u);
    pkt.insert(pkt.end(), {'v', 'o', 'r', 'b', 'i', 's'});
    push_u32_le(pkt, 0u); // vorbis_version
    pkt.push_back(static_cast<uint8_t>(channels));
    push_u32_le(pkt, sample_rate);
    push_u32_le(pkt, 0u); // bitrate_maximum
    push_u32_le(pkt, 0u); // bitrate_nominal
    push_u32_le(pkt, 0u); // bitrate_minimum
    pkt.push_back(static_cast<uint8_t>((bs_short_log2 & 0x0Fu) | ((bs_long_log2 & 0x0Fu) << 4u)));
    pkt.push_back(0x01u); // framing flag
    return pkt;
}

std::vector<uint8_t> build_comment_packet() {
    static constexpr const char kVendor[] = "proscenia";
    constexpr uint32_t kVendorLen = sizeof(kVendor) - 1u;
    std::vector<uint8_t> pkt;
    pkt.reserve(7u + 4u + kVendorLen + 4u + 1u);
    pkt.push_back(0x03u);
    pkt.insert(pkt.end(), {'v', 'o', 'r', 'b', 'i', 's'});
    push_u32_le(pkt, kVendorLen);
    pkt.insert(pkt.end(), kVendor, kVendor + kVendorLen);
    push_u32_le(pkt, 0u); // user comment count
    pkt.push_back(0x01u); // framing flag
    return pkt;
}

} // namespace

Result<std::vector<uint8_t>> rebuild_fsb5_vorbis_to_ogg(
    const Fsb5Sample& sample,
    std::span<const uint8_t> sample_payload,
    std::span<const uint8_t> setup_header_packet,
    uint8_t blocksize_short_log2,
    uint8_t blocksize_long_log2) {
    if (sample.channels == 0u || sample.channels > 8u || sample.frequency == 0u) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::InvalidArgument,
                                                  "Invalid FSB5 Vorbis sample format");
    }
    if (setup_header_packet.size() < 7u || setup_header_packet[0] != 0x05u ||
        std::memcmp(setup_header_packet.data() + 1u, "vorbis", 6) != 0) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                  "Invalid Vorbis setup header packet");
    }

    const auto ident = build_ident_packet(sample.channels, sample.frequency, blocksize_short_log2,
                                          blocksize_long_log2);
    const auto comment = build_comment_packet();

    std::vector<uint8_t> ogg;
    ogg.reserve(sample_payload.size() + setup_header_packet.size() + 256u);

    constexpr uint32_t kSerial = 1u;
    uint32_t page_seq = 0u;
    // Page 0: BOS containing identification packet only (per Ogg Vorbis spec).
    append_ogg_page(ogg, 0x02u /* BOS */, 0u, kSerial, page_seq++, {ident});
    // Page 1: comment + setup packets.
    append_ogg_page(ogg, 0x00u, 0u, kSerial, page_seq++, {comment, setup_header_packet});

    // Slice raw FSB5 Vorbis packets: [u16 packet_size][packet_bytes]...
    std::vector<std::span<const uint8_t>> page_packets;
    size_t seg_count = 0;
    size_t pos = 0;
    bool emitted_audio = false;
    auto flush_audio_page = [&](bool is_eos) {
        if (page_packets.empty()) return;
        const uint8_t flags = is_eos ? 0x04u /* EOS */ : 0x00u;
        const uint64_t gpos = is_eos ? sample.samples : 0u;
        append_ogg_page(ogg, flags, gpos, kSerial, page_seq++, page_packets);
        page_packets.clear();
        seg_count = 0;
        emitted_audio = true;
    };

    while (pos + 2u <= sample_payload.size()) {
        const uint16_t pkt_len = static_cast<uint16_t>(
            static_cast<uint16_t>(sample_payload[pos]) |
            (static_cast<uint16_t>(sample_payload[pos + 1u]) << 8u));
        pos += 2u;
        if (pkt_len == 0u || pos + pkt_len > sample_payload.size()) {
            break;
        }
        const size_t needed_segs = (static_cast<size_t>(pkt_len) / 255u) + 1u;
        if (!page_packets.empty() && seg_count + needed_segs > 250u) {
            flush_audio_page(false);
        }
        page_packets.push_back(sample_payload.subspan(pos, pkt_len));
        seg_count += needed_segs;
        pos += pkt_len;
    }

    if (!page_packets.empty()) {
        flush_audio_page(true);
    } else if (!emitted_audio) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                  "FSB5 Vorbis sample contains no audio packets");
    }

    return Result<std::vector<uint8_t>>::ok(std::move(ogg));
}

} // namespace proscenia
