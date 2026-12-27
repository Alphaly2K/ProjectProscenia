#include "proscenia/assets/binary_reader.hpp"
#include "proscenia/assets/fsb5.hpp"
#include "proscenia/assets/fsb5_vorbis_ogg.hpp"
#if defined(PROSCENIA_HAS_SDL_AUDIO)
#include "proscenia/audio/sdl_audio_backend.hpp"
#elif defined(PROSCENIA_HAS_AVAUDIO)
#include "proscenia/audio/av_audio_backend.hpp"
#endif

#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr,
                     "Usage: proscenia_audio_smoke <resources.resource> <vorbis_headers_dir> "
                     "[--limit N] [--play-ms N]\n");
        return 2;
    }
    size_t limit = 0;
    uint32_t play_ms = 0;
    for (int i = 3; i < argc; ++i) {
        if (std::string(argv[i]) == "--limit" && i + 1 < argc) {
            limit = static_cast<size_t>(std::strtoull(argv[++i], nullptr, 10));
        } else if (std::string(argv[i]) == "--play-ms" && i + 1 < argc) {
            play_ms = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        }
    }

    auto raw_r = proscenia::read_file_bytes(argv[1], 1024ull * 1024ull * 1024ull);
    if (!raw_r) {
        std::fprintf(stderr, "read failed: %s\n", raw_r.error().message.c_str());
        return 1;
    }
    const auto& buf = raw_r.value();

    // Load <crc32hex>.bin Vorbis setup headers.
    std::unordered_map<uint32_t, std::vector<uint8_t>> setup_headers;
    for (const auto& ent : fs::directory_iterator(argv[2])) {
        if (!ent.is_regular_file() || ent.path().extension() != ".bin") continue;
        const std::string stem = ent.path().stem().string();
        const uint32_t crc = static_cast<uint32_t>(std::strtoul(stem.c_str(), nullptr, 16));
        if (auto hr = proscenia::read_file_bytes(ent.path().string(), 1024u * 1024u); hr) {
            setup_headers.emplace(crc, std::move(hr.value()));
        }
    }
    std::printf("loaded_setup_headers=%zu\n", setup_headers.size());

    size_t total = 0;
    size_t decoded_ok = 0;
    size_t nonzero_rms = 0;
    size_t fail = 0;
    uint64_t total_frames = 0;
    double first_rms = 0.0;
    size_t off = 0;

    while (off + 60u <= buf.size()) {
        if (buf[off] != 'F' || buf[off + 1] != 'S' || buf[off + 2] != 'B' || buf[off + 3] != '5') {
            ++off;
            continue;
        }
        auto u32_at = [&](size_t p) -> uint32_t {
            return static_cast<uint32_t>(buf[p]) | (static_cast<uint32_t>(buf[p + 1]) << 8u) |
                   (static_cast<uint32_t>(buf[p + 2]) << 16u) |
                   (static_cast<uint32_t>(buf[p + 3]) << 24u);
        };
        const uint32_t ver = u32_at(off + 4u);
        const uint32_t shdr_sz = u32_at(off + 12u);
        const uint32_t name_sz = u32_at(off + 16u);
        const uint32_t data_sz = u32_at(off + 20u);
        const uint32_t mode = u32_at(off + 24u);
        const uint64_t hdr_sz = (ver == 0u) ? 64u : 60u;
        const uint64_t bank_sz = hdr_sz + shdr_sz + name_sz + data_sz;
        if (ver > 1u || mode != 15u || off + bank_sz > buf.size()) {
            off += 4u;
            continue;
        }
        auto bank_r = proscenia::Fsb5Bank::parse(std::span<const uint8_t>(buf.data() + off, bank_sz));
        if (!bank_r) {
            off += 4u;
            continue;
        }
        const auto& bank = bank_r.value();
        for (const auto& s : bank.samples) {
            if (limit > 0 && total >= limit) break;
            ++total;
            auto hit = setup_headers.find(s.vorbis_crc32);
            if (!s.has_vorbis_meta || hit == setup_headers.end() ||
                bank.data_section_offset + s.data_offset + s.data_size > bank_sz) {
                ++fail;
                continue;
            }
            const std::span<const uint8_t> payload(
                buf.data() + off + bank.data_section_offset + s.data_offset, s.data_size);
            auto ogg_r = proscenia::rebuild_fsb5_vorbis_to_ogg(s, payload, hit->second);
            if (!ogg_r) {
                ++fail;
                continue;
            }
            int ch = 0;
            int rate = 0;
            short* pcm = nullptr;
            const int frames = stb_vorbis_decode_memory(
                ogg_r.value().data(), static_cast<int>(ogg_r.value().size()), &ch, &rate, &pcm);
            if (frames > 0 && pcm) {
                ++decoded_ok;
                total_frames += static_cast<uint64_t>(frames);
                double sum_sq = 0.0;
                const int n = frames * ch;
                for (int i = 0; i < n; ++i) {
                    const double v = static_cast<double>(pcm[i]) / 32768.0;
                    sum_sq += v * v;
                }
                const double rms = std::sqrt(sum_sq / static_cast<double>(n));
                if (rms > 1e-5) ++nonzero_rms;
                if (decoded_ok == 1u) {
                    first_rms = rms;
#if defined(PROSCENIA_HAS_SDL_AUDIO)
                    if (play_ms > 0u) {
                        proscenia::SdlAudioBackend audio;
                        if (auto ir = audio.initialize(); ir) {
                            proscenia::PcmAudioBuffer buf_desc{};
                            buf_desc.sample_rate = static_cast<uint32_t>(rate);
                            buf_desc.channels = static_cast<uint32_t>(ch);
                            buf_desc.samples =
                                std::span<const int16_t>(pcm, static_cast<size_t>(n));
                            buf_desc.gain = 0.0f; // Silent gain for CI/automated verification.
                            auto vr = audio.play_pcm_s16(buf_desc);
                            std::this_thread::sleep_for(std::chrono::milliseconds(play_ms));
                            audio.update(static_cast<float>(play_ms) / 1000.0f);
                            std::printf("sdl_audio_play: ok=%d voice=%llu active=%u rate=%d ch=%d frames=%d\n",
                                        vr.has_value() ? 1 : 0,
                                        static_cast<unsigned long long>(vr ? vr.value() : 0u),
                                        audio.active_voice_count(), rate, ch, frames);
                            audio.stop_all();
                            audio.shutdown();
                        } else {
                            std::printf("sdl_audio_play: init_failed=%s\n",
                                        ir.error().message.c_str());
                            ++fail;
                        }
                    }
#elif defined(PROSCENIA_HAS_AVAUDIO)
                    if (play_ms > 0u) {
                        proscenia::AVAudioEngineBackend av;
                        if (auto ir = av.initialize(); ir) {
                            proscenia::PcmAudioBuffer buf_desc{};
                            buf_desc.sample_rate = static_cast<uint32_t>(rate);
                            buf_desc.channels = static_cast<uint32_t>(ch);
                            buf_desc.samples =
                                std::span<const int16_t>(pcm, static_cast<size_t>(n));
                            buf_desc.gain = 0.0f; // Silent gain for CI/automated verification.
                            auto vr = av.play_pcm_s16(buf_desc);
                            std::this_thread::sleep_for(std::chrono::milliseconds(play_ms));
                            av.update(static_cast<float>(play_ms) / 1000.0f);
                            std::printf("avaudio_play: ok=%d voice=%llu active=%u rate=%d ch=%d frames=%d\n",
                                        vr.has_value() ? 1 : 0,
                                        static_cast<unsigned long long>(vr ? vr.value() : 0u),
                                        av.active_voice_count(), rate, ch, frames);
                            av.stop_all();
                            av.shutdown();
                        } else {
                            std::printf("avaudio_play: init_failed=%s\n",
                                        ir.error().message.c_str());
                            ++fail;
                        }
                    }
#endif
                }
                std::free(pcm);
            } else {
                ++fail;
            }
        }
        off += static_cast<size_t>(bank_sz);
        if (limit > 0 && total >= limit) break;
    }

    std::printf("audio_smoke: total=%zu decoded_ok=%zu nonzero_rms=%zu fail=%zu total_frames=%llu first_rms=%.4f\n",
                total, decoded_ok, nonzero_rms, fail,
                static_cast<unsigned long long>(total_frames), first_rms);
    return fail == 0 ? 0 : 1;
}
