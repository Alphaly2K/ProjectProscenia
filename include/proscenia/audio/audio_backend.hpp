#pragma once

#include "proscenia/core/result.hpp"

#include <cstdint>
#include <span>
#include <string_view>

namespace proscenia {

struct PcmAudioBuffer {
    uint32_t sample_rate = 0;
    uint32_t channels = 0;
    std::span<const int16_t> samples; // Interleaved signed 16-bit PCM.
    bool loop = false;
    float gain = 1.0f;
};

// Abstract audio boundary (implementations: NullAudioBackend, AVAudioEngineBackend, future miniaudio).
class AudioBackend {
public:
    virtual ~AudioBackend() = default;

    [[nodiscard]] virtual std::string_view name() const noexcept = 0;
    [[nodiscard]] virtual Result<void> initialize() = 0;
    virtual void update(float dt_seconds) = 0;
    virtual void shutdown() = 0;

    // Optional PCM voice submission (returns opaque voice ID or 0 if backend is silent/null).
    [[nodiscard]] virtual Result<uint64_t> play_pcm_s16(const PcmAudioBuffer& buffer) {
        (void)buffer;
        return Result<uint64_t>::ok(0u);
    }
    // Optional pull-based float32 interleaved PCM streaming voice (for AudioClip.Create streams).
    [[nodiscard]] virtual Result<uint64_t> create_pcm_stream(uint32_t sample_rate,
                                                             uint32_t channels, float gain) {
        (void)sample_rate;
        (void)channels;
        (void)gain;
        return Result<uint64_t>::ok(0u);
    }
    [[nodiscard]] virtual uint32_t stream_free_frames(uint64_t voice_id) const noexcept {
        (void)voice_id;
        return 0u;
    }
    virtual void push_pcm_stream_f32(uint64_t voice_id,
                                     std::span<const float> interleaved_samples) {
        (void)voice_id;
        (void)interleaved_samples;
    }
    virtual void set_voice_gain(uint64_t voice_id, float gain) {
        (void)voice_id;
        (void)gain;
    }
    virtual void stop_voice(uint64_t voice_id) { (void)voice_id; }
    virtual void stop_all() {}
    [[nodiscard]] virtual uint32_t active_voice_count() const noexcept { return 0u; }
};

class NullAudioBackend final : public AudioBackend {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return "null"; }
    [[nodiscard]] Result<void> initialize() override { return Result<void>::ok(); }
    void update(float) override {}
    void shutdown() override {}
};

} // namespace proscenia
