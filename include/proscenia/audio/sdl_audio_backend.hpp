#pragma once

#include "proscenia/audio/audio_backend.hpp"

#include <memory>

namespace proscenia {

// Cross-platform SDL3 AudioStream backend (macOS / Linux / Windows / Android / iOS).
// Compiles cleanly behind PIMPL so no SDL headers leak to engine callers.
class SdlAudioBackend final : public AudioBackend {
public:
    SdlAudioBackend();
    ~SdlAudioBackend() override;

    SdlAudioBackend(const SdlAudioBackend&) = delete;
    SdlAudioBackend& operator=(const SdlAudioBackend&) = delete;

    [[nodiscard]] std::string_view name() const noexcept override { return "sdl3"; }
    [[nodiscard]] Result<void> initialize() override;
    void update(float dt_seconds) override;
    void shutdown() override;

    [[nodiscard]] Result<uint64_t> play_pcm_s16(const PcmAudioBuffer& buffer) override;
    [[nodiscard]] Result<uint64_t> create_pcm_stream(uint32_t sample_rate, uint32_t channels,
                                                     float gain) override;
    [[nodiscard]] uint32_t stream_free_frames(uint64_t voice_id) const noexcept override;
    void push_pcm_stream_f32(uint64_t voice_id,
                             std::span<const float> interleaved_samples) override;
    void set_voice_gain(uint64_t voice_id, float gain) override;
    void stop_voice(uint64_t voice_id) override;
    void stop_all() override;
    [[nodiscard]] uint32_t active_voice_count() const noexcept override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace proscenia
