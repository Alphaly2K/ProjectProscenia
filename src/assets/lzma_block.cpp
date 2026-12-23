#include "proscenia/assets/lzma_block.hpp"

#include <array>
#include <cstring>

namespace proscenia {

namespace {

constexpr uint32_t kTopValue = 1u << 24u;
constexpr uint32_t kNumBitModelTotalBits = 11u;
constexpr uint32_t kBitModelTotal = 1u << kNumBitModelTotalBits;
constexpr uint32_t kNumMoveBits = 5u;
constexpr uint16_t kProbInit = static_cast<uint16_t>(kBitModelTotal >> 1u);

constexpr uint32_t kNumStates = 12u;
constexpr uint32_t kNumPosStatesMax = 16u;
constexpr uint32_t kNumLenToPosStates = 4u;
constexpr uint32_t kNumAlignBits = 4u;
constexpr uint32_t kStartPosModelIndex = 4u;
constexpr uint32_t kEndPosModelIndex = 14u;
constexpr uint32_t kNumFullDistances = 1u << (kEndPosModelIndex / 2u); // 128
constexpr uint32_t kMatchMinLen = 2u;
constexpr uint32_t kNumLowLenBits = 3u;
constexpr uint32_t kNumMidLenBits = 3u;
constexpr uint32_t kNumHighLenBits = 8u;
constexpr uint32_t kNumLowLenSymbols = 1u << kNumLowLenBits;
constexpr uint32_t kNumMidLenSymbols = 1u << kNumMidLenBits;
constexpr uint32_t kNumHighLenSymbols = 1u << kNumHighLenBits;

constexpr size_t kMaxOutput = 256u * 1024u * 1024u;
constexpr uint32_t kMaxDictSize = 128u * 1024u * 1024u;

struct RangeDecoder {
    std::span<const uint8_t> src;
    size_t pos = 0;
    uint32_t range = 0xFFFFFFFFu;
    uint32_t code = 0;
    bool corrupted = false;

    uint8_t next_byte() noexcept {
        if (pos < src.size()) {
            return src[pos++];
        }
        corrupted = true;
        return 0;
    }

    bool init(size_t start_pos) noexcept {
        pos = start_pos;
        if (src.size() - pos < 5u) {
            return false;
        }
        const uint8_t first = next_byte();
        if (first != 0u) {
            return false;
        }
        range = 0xFFFFFFFFu;
        code = 0u;
        for (int i = 0; i < 4; ++i) {
            code = (code << 8u) | next_byte();
        }
        return !corrupted;
    }

    void normalize() noexcept {
        if (range < kTopValue) {
            range <<= 8u;
            code = (code << 8u) | next_byte();
        }
    }

    uint32_t decode_bit(uint16_t& prob) noexcept {
        normalize();
        const uint32_t bound = (range >> kNumBitModelTotalBits) * static_cast<uint32_t>(prob);
        if (code < bound) {
            range = bound;
            prob = static_cast<uint16_t>(
                prob + ((kBitModelTotal - static_cast<uint32_t>(prob)) >> kNumMoveBits));
            return 0u;
        }
        range -= bound;
        code -= bound;
        prob = static_cast<uint16_t>(prob - (static_cast<uint32_t>(prob) >> kNumMoveBits));
        return 1u;
    }

    uint32_t decode_direct_bits(uint32_t num_bits) noexcept {
        uint32_t res = 0u;
        for (uint32_t i = 0u; i < num_bits; ++i) {
            normalize();
            range >>= 1u;
            const uint32_t t = (code - range) >> 31u;
            code -= range & (t - 1u);
            res = (res << 1u) | (1u - t);
        }
        return res;
    }

    uint32_t decode_bit_tree(uint16_t* probs, uint32_t num_bits) noexcept {
        uint32_t m = 1u;
        for (uint32_t i = 0u; i < num_bits; ++i) {
            m = (m << 1u) | decode_bit(probs[m]);
        }
        return m - (1u << num_bits);
    }

    uint32_t decode_bit_tree_reverse(uint16_t* probs, uint32_t num_bits) noexcept {
        uint32_t m = 1u;
        uint32_t symbol = 0u;
        for (uint32_t i = 0u; i < num_bits; ++i) {
            const uint32_t bit = decode_bit(probs[m]);
            m = (m << 1u) | bit;
            symbol |= (bit << i);
        }
        return symbol;
    }
};

struct LenDecoder {
    uint16_t choice = kProbInit;
    uint16_t choice2 = kProbInit;
    std::array<std::array<uint16_t, kNumLowLenSymbols>, kNumPosStatesMax> low{};
    std::array<std::array<uint16_t, kNumMidLenSymbols>, kNumPosStatesMax> mid{};
    std::array<uint16_t, kNumHighLenSymbols> high{};

    void reset() noexcept {
        choice = kProbInit;
        choice2 = kProbInit;
        for (auto& r : low) r.fill(kProbInit);
        for (auto& r : mid) r.fill(kProbInit);
        high.fill(kProbInit);
    }

    uint32_t decode(RangeDecoder& rd, uint32_t pos_state) noexcept {
        if (rd.decode_bit(choice) == 0u) {
            return rd.decode_bit_tree(low[pos_state].data(), kNumLowLenBits);
        }
        if (rd.decode_bit(choice2) == 0u) {
            return kNumLowLenSymbols + rd.decode_bit_tree(mid[pos_state].data(), kNumMidLenBits);
        }
        return kNumLowLenSymbols + kNumMidLenSymbols +
               rd.decode_bit_tree(high.data(), kNumHighLenBits);
    }
};

uint32_t state_update_char(uint32_t s) noexcept {
    if (s < 4u) return 0u;
    if (s < 10u) return s - 3u;
    return s - 6u;
}

uint32_t state_update_match(uint32_t s) noexcept { return s < 7u ? 7u : 10u; }
uint32_t state_update_rep(uint32_t s) noexcept { return s < 7u ? 8u : 11u; }
uint32_t state_update_short_rep(uint32_t s) noexcept { return s < 7u ? 9u : 11u; }

} // namespace

Result<std::vector<uint8_t>> decompress_lzma_block(std::span<const uint8_t> src,
                                                   size_t uncompressed_size) {
    if (uncompressed_size > kMaxOutput) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                  "LZMA uncompressed size exceeds limit");
    }
    if (src.size() < 10u) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                  "LZMA header truncated");
    }

    uint32_t prop = src[0];
    if (prop >= 9u * 5u * 5u) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                  "Invalid LZMA properties byte");
    }
    const uint32_t lc = prop % 9u;
    prop /= 9u;
    const uint32_t lp = prop % 5u;
    const uint32_t pb = prop / 5u;
    if (lc + lp > 8u) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                  "LZMA lc+lp exceeds supported bound");
    }
    const uint32_t dict_size_raw =
        static_cast<uint32_t>(src[1]) | (static_cast<uint32_t>(src[2]) << 8u) |
        (static_cast<uint32_t>(src[3]) << 16u) | (static_cast<uint32_t>(src[4]) << 24u);
    if (dict_size_raw > kMaxDictSize) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                  "LZMA dictionary size exceeds limit");
    }

    RangeDecoder rd;
    rd.src = src;
    if (!rd.init(5u)) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                  "Invalid LZMA range coder header");
    }

    std::vector<uint8_t> out;
    out.resize(uncompressed_size);
    if (uncompressed_size == 0u) {
        return Result<std::vector<uint8_t>>::ok(std::move(out));
    }

    const uint32_t pos_state_mask = (1u << pb) - 1u;
    const uint32_t lp_mask = (1u << lp) - 1u;
    const size_t lit_prob_count = static_cast<size_t>(0x300u) << (lc + lp);
    std::vector<uint16_t> lit_probs(lit_prob_count, kProbInit);

    std::array<uint16_t, kNumStates * kNumPosStatesMax> is_match{};
    std::array<uint16_t, kNumStates> is_rep{};
    std::array<uint16_t, kNumStates> is_rep_g0{};
    std::array<uint16_t, kNumStates> is_rep_g1{};
    std::array<uint16_t, kNumStates> is_rep_g2{};
    std::array<uint16_t, kNumStates * kNumPosStatesMax> is_rep0_long{};
    std::array<std::array<uint16_t, 64u>, kNumLenToPosStates> pos_slot_probs{};
    std::array<uint16_t, kNumFullDistances - kEndPosModelIndex + 1u> pos_decoders{};
    std::array<uint16_t, 1u << kNumAlignBits> align_probs{};
    is_match.fill(kProbInit);
    is_rep.fill(kProbInit);
    is_rep_g0.fill(kProbInit);
    is_rep_g1.fill(kProbInit);
    is_rep_g2.fill(kProbInit);
    is_rep0_long.fill(kProbInit);
    for (auto& r : pos_slot_probs) r.fill(kProbInit);
    pos_decoders.fill(kProbInit);
    align_probs.fill(kProbInit);

    LenDecoder len_dec;
    LenDecoder rep_len_dec;
    len_dec.reset();
    rep_len_dec.reset();

    uint32_t state = 0u;
    uint32_t rep0 = 0u;
    uint32_t rep1 = 0u;
    uint32_t rep2 = 0u;
    uint32_t rep3 = 0u;
    size_t out_pos = 0u;
    uint8_t prev_byte = 0u;

    while (out_pos < uncompressed_size) {
        const uint32_t pos_state = static_cast<uint32_t>(out_pos) & pos_state_mask;
        const uint32_t state_pos_idx = (state << 4u) + pos_state;
        if (rd.decode_bit(is_match[state_pos_idx]) == 0u) {
            const size_t lit_state =
                ((static_cast<size_t>(out_pos) & lp_mask) << lc) + (prev_byte >> (8u - lc));
            uint16_t* probs = lit_probs.data() + lit_state * 0x300u;
            uint32_t symbol = 1u;
            if (state >= 7u) {
                if (static_cast<size_t>(rep0) + 1u > out_pos) {
                    return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                              "LZMA match literal out of bounds");
                }
                uint32_t match_byte = out[out_pos - static_cast<size_t>(rep0) - 1u];
                do {
                    const uint32_t match_bit = (match_byte >> 7u) & 1u;
                    match_byte <<= 1u;
                    const uint32_t bit =
                        rd.decode_bit(probs[((1u + match_bit) << 8u) + symbol]);
                    symbol = (symbol << 1u) | bit;
                    if (match_bit != bit) {
                        while (symbol < 0x100u) {
                            symbol = (symbol << 1u) | rd.decode_bit(probs[symbol]);
                        }
                        break;
                    }
                } while (symbol < 0x100u);
            } else {
                while (symbol < 0x100u) {
                    symbol = (symbol << 1u) | rd.decode_bit(probs[symbol]);
                }
            }
            prev_byte = static_cast<uint8_t>(symbol & 0xFFu);
            out[out_pos++] = prev_byte;
            state = state_update_char(state);
        } else {
            uint32_t len = 0u;
            if (rd.decode_bit(is_rep[state]) == 1u) {
                if (rd.decode_bit(is_rep_g0[state]) == 0u) {
                    if (rd.decode_bit(is_rep0_long[state_pos_idx]) == 0u) {
                        state = state_update_short_rep(state);
                        if (static_cast<size_t>(rep0) + 1u > out_pos) {
                            return Result<std::vector<uint8_t>>::fail(
                                ErrorCode::FormatError, "LZMA short rep distance out of bounds");
                        }
                        prev_byte = out[out_pos - static_cast<size_t>(rep0) - 1u];
                        out[out_pos++] = prev_byte;
                        continue;
                    }
                } else {
                    uint32_t dist = 0u;
                    if (rd.decode_bit(is_rep_g1[state]) == 0u) {
                        dist = rep1;
                    } else {
                        if (rd.decode_bit(is_rep_g2[state]) == 0u) {
                            dist = rep2;
                        } else {
                            dist = rep3;
                            rep3 = rep2;
                        }
                        rep2 = rep1;
                    }
                    rep1 = rep0;
                    rep0 = dist;
                }
                len = rep_len_dec.decode(rd, pos_state) + kMatchMinLen;
                state = state_update_rep(state);
            } else {
                rep3 = rep2;
                rep2 = rep1;
                rep1 = rep0;
                len = len_dec.decode(rd, pos_state) + kMatchMinLen;
                state = state_update_match(state);
                const uint32_t pos_state_len =
                    (len - kMatchMinLen < kNumLenToPosStates) ? (len - kMatchMinLen)
                                                              : (kNumLenToPosStates - 1u);
                const uint32_t pos_slot =
                    rd.decode_bit_tree(pos_slot_probs[pos_state_len].data(), 6u);
                if (pos_slot >= kStartPosModelIndex) {
                    const uint32_t num_direct_bits = (pos_slot >> 1u) - 1u;
                    rep0 = (2u | (pos_slot & 1u)) << num_direct_bits;
                    if (pos_slot < kEndPosModelIndex) {
                        const uint32_t dec_base = rep0 - pos_slot;
                        if (dec_base + (1u << num_direct_bits) > pos_decoders.size()) {
                            return Result<std::vector<uint8_t>>::fail(
                                ErrorCode::FormatError, "LZMA pos_decoder offset out of bounds");
                        }
                        rep0 += rd.decode_bit_tree_reverse(
                            pos_decoders.data() + dec_base, num_direct_bits);
                    } else {
                        rep0 += rd.decode_direct_bits(num_direct_bits - kNumAlignBits)
                                << kNumAlignBits;
                        rep0 += rd.decode_bit_tree_reverse(align_probs.data(), kNumAlignBits);
                    }
                } else {
                    rep0 = pos_slot;
                }
                if (rep0 == 0xFFFFFFFFu) {
                    break; // End-of-stream marker
                }
            }

            const size_t dist = static_cast<size_t>(rep0) + 1u;
            if (dist > out_pos) {
                return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                          "LZMA match distance out of bounds");
            }
            if (len > uncompressed_size - out_pos) {
                return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                          "LZMA match length exceeds output size");
            }
            for (uint32_t i = 0u; i < len; ++i) {
                prev_byte = out[out_pos - dist];
                out[out_pos++] = prev_byte;
            }
        }
        if (rd.corrupted) {
            return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                      "LZMA input stream truncated");
        }
    }

    if (out_pos != uncompressed_size) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::FormatError,
                                                  "LZMA decoded size mismatch");
    }
    return Result<std::vector<uint8_t>>::ok(std::move(out));
}

} // namespace proscenia
