#pragma once

#include "unitas/core/result.hpp"

#include <cstdint>
#include <span>
#include <string_view>

namespace unitas {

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

} // namespace unitas
