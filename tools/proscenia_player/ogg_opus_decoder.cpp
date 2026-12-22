#include "ogg_opus_decoder.hpp"

#include <opus.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace proscenia {

namespace {

constexpr int32_t kOpusSampleRate = 48000;
// RFC 6716 max Opus packet duration is 120 ms (5760 samples @ 48 kHz).
constexpr int32_t kMaxPacketFrames = 5760;
// RFC 7845 recommends 80 ms (3840 samples @ 48 kHz) pre-roll when seeking.
constexpr int64_t kSeekPreRollSamples = 3840;

uint16_t read_u16_le(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(static_cast<unsigned>(p[0]) | (static_cast<unsigned>(p[1]) << 8u));
}

int16_t read_i16_le(const uint8_t* p) noexcept {
    return static_cast<int16_t>(read_u16_le(p));
}

int64_t read_i64_le(const uint8_t* p) noexcept {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(p[i]) << static_cast<unsigned>(i * 8);
    }
    return static_cast<int64_t>(v);
}

struct OpusPacketRef {
    size_t offset = 0;
    uint32_t size = 0;
    int64_t start_sample = 0;
    int32_t nb_samples = 0;
};

struct OggOpusState {
    std::vector<std::vector<uint8_t>> packets;
    std::vector<OpusPacketRef> index;
    OpusDecoder* decoder = nullptr;
    int32_t channels = 2;
    int32_t pre_skip = 0;
    float gain = 1.0f;
    int64_t total_raw_samples = 0; // End sample before subtracting pre_skip (at 48 kHz).
    int64_t total_frames = 0;      // Playable frames after pre_skip.
    size_t next_pkt = 0;
    int64_t raw_cursor = 0;
    int64_t skip_remaining = 0;
    std::vector<float> scratch;
    size_t scratch_pos_frames = 0;
    size_t scratch_len_frames = 0;

    ~OggOpusState() {
        if (decoder) {
            opus_decoder_destroy(decoder);
            decoder = nullptr;
        }
    }
};

void reset_decode_cursor(OggOpusState& st, int64_t target_frame) {
    if (!st.decoder) return;
    target_frame = std::clamp<int64_t>(target_frame, 0, st.total_frames);
    const int64_t target_raw = target_frame + st.pre_skip;
    const int64_t roll_raw = std::max<int64_t>(0, target_raw - kSeekPreRollSamples);

    size_t pkt_idx = 0;
    if (!st.index.empty()) {
        auto it = std::upper_bound(
            st.index.begin(), st.index.end(), roll_raw,
            [](int64_t value, const OpusPacketRef& ref) { return value < ref.start_sample; });
        if (it != st.index.begin()) {
            --it;
        }
        pkt_idx = static_cast<size_t>(it - st.index.begin());
    }

    opus_decoder_ctl(st.decoder, OPUS_RESET_STATE);
    st.next_pkt = pkt_idx;
    st.raw_cursor = st.index.empty() ? 0 : st.index[pkt_idx].start_sample;
    st.skip_remaining = std::max<int64_t>(0, target_raw - st.raw_cursor);
    st.scratch_pos_frames = 0;
    st.scratch_len_frames = 0;
}

bool parse_ogg_packets(const uint8_t* data, size_t len,
                       std::vector<std::vector<uint8_t>>& out_packets,
                       int64_t& out_last_granule) {
    out_packets.clear();
    out_last_granule = -1;
    size_t pos = 0;
    std::vector<uint8_t> cur;
    bool have_cur = false;
    bool saw_opus_head = false;
    int64_t last_granule = -1;
    uint32_t stream_serial = 0;
    bool have_serial = false;

    while (pos + 27 <= len) {
        if (std::memcmp(data + pos, "OggS", 4) != 0 || data[pos + 4] != 0) {
            return false;
        }
        const uint8_t header_type = data[pos + 5];
        const int64_t granule = read_i64_le(data + pos + 6);
        uint32_t serial = 0;
        std::memcpy(&serial, data + pos + 14, 4);
        const uint8_t num_segs = data[pos + 26];
        const size_t seg_table_off = pos + 27;
        const size_t body_off = seg_table_off + num_segs;
        if (body_off > len) return false;

        size_t body_len = 0;
        for (uint8_t i = 0; i < num_segs; ++i) {
            body_len += data[seg_table_off + i];
        }
        if (body_off + body_len > len) return false;

        // Track only the first logical bitstream (OpusHead).
        if (!have_serial) {
            stream_serial = serial;
            have_serial = true;
        } else if (serial != stream_serial) {
            pos = body_off + body_len;
            continue;
        }

        const bool continued = (header_type & 0x01u) != 0u;
        if (!continued && have_cur) {
            // Unexpected non-continued page while a packet was open; drop partial packet.
            cur.clear();
            have_cur = false;
        }

        size_t seg_pos = body_off;
        for (uint8_t i = 0; i < num_segs; ++i) {
            const uint8_t slen = data[seg_table_off + i];
            cur.insert(cur.end(), data + seg_pos, data + seg_pos + slen);
            seg_pos += slen;
            have_cur = true;
            if (slen < 255u) {
                if (!saw_opus_head) {
                    if (cur.size() >= 19 && std::memcmp(cur.data(), "OpusHead", 8) == 0) {
                        saw_opus_head = true;
                    } else {
                        return false;
                    }
                }
                out_packets.push_back(std::move(cur));
                cur.clear();
                have_cur = false;
            }
        }
        if (granule >= 0 && saw_opus_head) {
            last_granule = granule;
        }
        pos = body_off + body_len;
    }

    out_last_granule = last_granule;
    return saw_opus_head && out_packets.size() >= 2;
}

} // namespace

void* ogg_opus_load(const uint8_t* data, int32_t len) {
    if (!data || len < 47) return nullptr;
    if (std::memcmp(data, "OggS", 4) != 0) {
        std::fprintf(stderr, "[OPUS] unexpected header bytes: %02x %02x %02x %02x len=%d\n",
                     data[0], data[1], data[2], data[3], len);
        return nullptr;
    }

    auto st = std::make_unique<OggOpusState>();
    int64_t last_granule = -1;
    if (!parse_ogg_packets(data, static_cast<size_t>(len), st->packets, last_granule)) {
        std::fprintf(stderr, "[OPUS] failed to parse Ogg Opus packets (len=%d)\n", len);
        return nullptr;
    }

    const auto& head = st->packets[0];
    if (head.size() < 19 || std::memcmp(head.data(), "OpusHead", 8) != 0 || head[8] != 1) {
        return nullptr;
    }
    const int32_t ch = static_cast<int32_t>(head[9]);
    if (ch < 1 || ch > 2) {
        std::fprintf(stderr, "[OPUS] unsupported channel count %d\n", ch);
        return nullptr;
    }
    const uint8_t mapping_family = head[18];
    if (mapping_family != 0) {
        std::fprintf(stderr, "[OPUS] unsupported channel mapping family %u\n", mapping_family);
        return nullptr;
    }

    st->channels = ch;
    st->pre_skip = static_cast<int32_t>(read_u16_le(head.data() + 10));
    const int16_t gain_q8 = read_i16_le(head.data() + 16);
    st->gain = (gain_q8 == 0) ? 1.0f : std::pow(10.0f, static_cast<float>(gain_q8) / 5120.0f);

    int err = OPUS_OK;
    st->decoder = opus_decoder_create(kOpusSampleRate, st->channels, &err);
    if (!st->decoder || err != OPUS_OK) {
        return nullptr;
    }

    // Build sample-indexed table skipping OpusHead (0) and optional OpusTags (1).
    size_t first_audio = 1;
    if (st->packets.size() >= 2 && st->packets[1].size() >= 8 &&
        std::memcmp(st->packets[1].data(), "OpusTags", 8) == 0) {
        first_audio = 2;
    }

    int64_t cum_samples = 0;
    st->index.reserve(st->packets.size() > first_audio ? st->packets.size() - first_audio : 0);
    for (size_t i = first_audio; i < st->packets.size(); ++i) {
        const auto& pkt = st->packets[i];
        if (pkt.empty()) continue;
        const int nb =
            opus_packet_get_nb_samples(pkt.data(), static_cast<opus_int32>(pkt.size()),
                                       kOpusSampleRate);
        if (nb <= 0) continue;
        OpusPacketRef ref{};
        ref.offset = i; // Index into st->packets.
        ref.size = static_cast<uint32_t>(pkt.size());
        ref.start_sample = cum_samples;
        ref.nb_samples = static_cast<int32_t>(nb);
        st->index.push_back(ref);
        cum_samples += nb;
    }

    if (last_granule > st->pre_skip && last_granule <= cum_samples) {
        st->total_raw_samples = last_granule;
    } else {
        st->total_raw_samples = cum_samples;
    }
    st->total_frames = std::max<int64_t>(0, st->total_raw_samples - st->pre_skip);
    st->scratch.resize(static_cast<size_t>(kMaxPacketFrames) * static_cast<size_t>(st->channels));

    reset_decode_cursor(*st, 0);
    std::fprintf(stderr, "[OPUS] loaded %dHz %dch frames=%lld (%.2fs) pre_skip=%d pkts=%zu\n",
                 kOpusSampleRate, st->channels, static_cast<long long>(st->total_frames),
                 static_cast<double>(st->total_frames) / static_cast<double>(kOpusSampleRate),
                 st->pre_skip, st->index.size());
    return st.release();
}

int32_t ogg_opus_info(void* handle, int32_t* out_samples, int32_t* out_freq,
                      int32_t* out_channels) {
    if (!handle) return 0;
    const auto* st = static_cast<const OggOpusState*>(handle);
    if (out_samples) *out_samples = static_cast<int32_t>(st->total_frames);
    if (out_freq) *out_freq = kOpusSampleRate;
    if (out_channels) *out_channels = st->channels;
    return 1;
}

int32_t ogg_opus_read(void* handle, float* out_pcm, int32_t max_samples) {
    if (!handle || !out_pcm || max_samples <= 0) return 0;
    auto* st = static_cast<OggOpusState*>(handle);
    if (!st->decoder || st->channels <= 0) return 0;

    const int32_t max_frames = max_samples / st->channels;
    if (max_frames <= 0) return 0;

    int32_t written = 0;
    const size_t ch = static_cast<size_t>(st->channels);

    while (written < max_frames) {
        // Drain leftover decoded frames in scratch buffer.
        if (st->scratch_pos_frames < st->scratch_len_frames) {
            const size_t avail = st->scratch_len_frames - st->scratch_pos_frames;
            if (st->skip_remaining > 0) {
                const size_t to_skip =
                    static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(avail),
                                                          st->skip_remaining));
                st->scratch_pos_frames += to_skip;
                st->skip_remaining -= static_cast<int64_t>(to_skip);
                st->raw_cursor += static_cast<int64_t>(to_skip);
                continue;
            }
            const int64_t rem_raw = st->total_raw_samples - st->raw_cursor;
            if (rem_raw <= 0) {
                break;
            }
            const size_t take = static_cast<size_t>(
                std::min<int64_t>({static_cast<int64_t>(avail),
                                   static_cast<int64_t>(max_frames - written), rem_raw}));
            const float* src = st->scratch.data() + st->scratch_pos_frames * ch;
            float* dst = out_pcm + static_cast<size_t>(written) * ch;
            const size_t n_floats = take * ch;
            if (st->gain == 1.0f) {
                std::memcpy(dst, src, n_floats * sizeof(float));
            } else {
                for (size_t i = 0; i < n_floats; ++i) {
                    dst[i] = src[i] * st->gain;
                }
            }
            st->scratch_pos_frames += take;
            st->raw_cursor += static_cast<int64_t>(take);
            written += static_cast<int32_t>(take);
            continue;
        }

        if (st->next_pkt >= st->index.size() || st->raw_cursor >= st->total_raw_samples) {
            break;
        }

        const auto& ref = st->index[st->next_pkt++];
        const auto& pkt = st->packets[ref.offset];
        const int decoded = opus_decode_float(st->decoder, pkt.data(),
                                              static_cast<opus_int32>(pkt.size()),
                                              st->scratch.data(), kMaxPacketFrames, 0);
        if (decoded < 0) {
            std::fprintf(stderr, "[OPUS] decode error %d at pkt=%zu\n", decoded, st->next_pkt - 1);
            continue;
        }
        st->scratch_pos_frames = 0;
        st->scratch_len_frames = static_cast<size_t>(decoded);
    }

    if (written < max_frames) {
        const size_t tail_off = static_cast<size_t>(written) * ch;
        const size_t tail_floats = static_cast<size_t>(max_frames - written) * ch;
        std::memset(out_pcm + tail_off, 0, tail_floats * sizeof(float));
    }

    return written;
}

int32_t ogg_opus_seek(void* handle, int32_t sample_pos) {
    if (!handle) return 0;
    auto* st = static_cast<OggOpusState*>(handle);
    reset_decode_cursor(*st, static_cast<int64_t>(sample_pos));
    return 1;
}

void ogg_opus_free(void* handle) {
    delete static_cast<OggOpusState*>(handle);
}

} // namespace proscenia
