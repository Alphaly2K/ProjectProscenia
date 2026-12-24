#include "proscenia/audio/sdl_audio_backend.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

namespace proscenia {

namespace {

constexpr uint32_t kStreamCapacityFrames = 65536u; // ~1.36 s @ 48 kHz (matches AVAudio backend)

struct LoopPcmState {
    std::vector<uint8_t> pcm_bytes;
    size_t read_offset = 0;
};

void SDLCALL loop_audio_callback(void* userdata, SDL_AudioStream* stream, int additional_amount,
                                 int /*total_amount*/) {
    auto* state = static_cast<LoopPcmState*>(userdata);
    if (!state || state->pcm_bytes.empty() || additional_amount <= 0) return;

    const size_t total = state->pcm_bytes.size();
    size_t remaining = static_cast<size_t>(additional_amount);
    while (remaining > 0u) {
        const size_t avail = total - state->read_offset;
        const size_t chunk = std::min(remaining, avail);
        if (!SDL_PutAudioStreamData(stream, state->pcm_bytes.data() + state->read_offset,
                                    static_cast<int>(chunk))) {
            break;
        }
        state->read_offset += chunk;
        if (state->read_offset >= total) {
            state->read_offset = 0u;
        }
        remaining -= chunk;
    }
}

} // namespace

struct SdlAudioBackend::Impl {
    struct Voice {
        uint64_t id = 0;
        SDL_AudioStream* stream = nullptr;
        uint32_t channels = 0;
        uint32_t sample_rate = 0;
        bool is_stream = false;
        bool loop = false;
        std::unique_ptr<LoopPcmState> loop_state;
    };

    SDL_AudioDeviceID device_id = 0;
    std::vector<Voice> voices;
    uint64_t next_voice_id = 1;
    bool sdl_audio_inited = false;
    bool initialized = false;

    static void destroy_voice_stream(Voice& v) noexcept {
        if (!v.stream) return;
        SDL_SetAudioStreamGetCallback(v.stream, nullptr, nullptr);
        SDL_UnbindAudioStream(v.stream);
        SDL_DestroyAudioStream(v.stream);
        v.stream = nullptr;
        v.loop_state.reset();
    }
};

SdlAudioBackend::SdlAudioBackend() : impl_(std::make_unique<Impl>()) {}

SdlAudioBackend::~SdlAudioBackend() {
    shutdown();
}

Result<void> SdlAudioBackend::initialize() {
    if (impl_->initialized) {
        return Result<void>::ok();
    }
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        return Result<void>::fail(ErrorCode::IoError,
                                  std::string("SDL_InitSubSystem(AUDIO) failed: ") + SDL_GetError());
    }
    impl_->sdl_audio_inited = true;

    impl_->device_id = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, nullptr);
    if (impl_->device_id == 0) {
        const std::string msg = std::string("SDL_OpenAudioDevice failed: ") + SDL_GetError();
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        impl_->sdl_audio_inited = false;
        return Result<void>::fail(ErrorCode::IoError, msg);
    }
    (void)SDL_ResumeAudioDevice(impl_->device_id);
    impl_->initialized = true;
    return Result<void>::ok();
}

void SdlAudioBackend::update(float) {
    if (!impl_->initialized) return;
    auto& voices = impl_->voices;
    voices.erase(std::remove_if(voices.begin(), voices.end(),
                                [](Impl::Voice& v) {
                                    if (v.is_stream || v.loop) return false;
                                    if (!v.stream) return true;
                                    if (SDL_GetAudioStreamQueued(v.stream) == 0 &&
                                        SDL_GetAudioStreamAvailable(v.stream) == 0) {
                                        Impl::destroy_voice_stream(v);
                                        return true;
                                    }
                                    return false;
                                }),
                 voices.end());
}

void SdlAudioBackend::shutdown() {
    if (!impl_) return;
    stop_all();
    if (impl_->device_id != 0) {
        SDL_CloseAudioDevice(impl_->device_id);
        impl_->device_id = 0;
    }
    if (impl_->sdl_audio_inited) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        impl_->sdl_audio_inited = false;
    }
    impl_->initialized = false;
}

Result<uint64_t> SdlAudioBackend::play_pcm_s16(const PcmAudioBuffer& buffer) {
    if (!impl_->initialized || impl_->device_id == 0) {
        return Result<uint64_t>::fail(ErrorCode::InternalError, "SdlAudioBackend not initialized");
    }
    if (buffer.sample_rate == 0u || buffer.channels == 0u || buffer.channels > 8u ||
        buffer.samples.empty() || (buffer.samples.size() % buffer.channels) != 0u) {
        return Result<uint64_t>::fail(ErrorCode::InvalidArgument, "Invalid PCM audio buffer");
    }

    SDL_AudioSpec spec{};
    spec.format = SDL_AUDIO_S16;
    spec.channels = static_cast<int>(buffer.channels);
    spec.freq = static_cast<int>(buffer.sample_rate);

    SDL_AudioStream* stream = SDL_CreateAudioStream(&spec, nullptr);
    if (!stream) {
        return Result<uint64_t>::fail(ErrorCode::IoError,
                                      std::string("SDL_CreateAudioStream failed: ") + SDL_GetError());
    }
    (void)SDL_SetAudioStreamGain(stream, std::clamp(buffer.gain, 0.0f, 1.0f));

    const size_t nbytes = buffer.samples.size() * sizeof(int16_t);
    Impl::Voice voice{};
    voice.id = impl_->next_voice_id++;
    voice.stream = stream;
    voice.channels = buffer.channels;
    voice.sample_rate = buffer.sample_rate;
    voice.is_stream = false;
    voice.loop = buffer.loop;

    if (!SDL_BindAudioStream(impl_->device_id, stream)) {
        const std::string msg = std::string("SDL_BindAudioStream failed: ") + SDL_GetError();
        SDL_DestroyAudioStream(stream);
        return Result<uint64_t>::fail(ErrorCode::IoError, msg);
    }

    if (buffer.loop) {
        voice.loop_state = std::make_unique<LoopPcmState>();
        voice.loop_state->pcm_bytes.resize(nbytes);
        std::memcpy(voice.loop_state->pcm_bytes.data(), buffer.samples.data(), nbytes);
        voice.loop_state->read_offset = 0u;
        if (!SDL_SetAudioStreamGetCallback(stream, loop_audio_callback, voice.loop_state.get())) {
            const std::string msg =
                std::string("SDL_SetAudioStreamGetCallback failed: ") + SDL_GetError();
            SDL_UnbindAudioStream(stream);
            SDL_DestroyAudioStream(stream);
            return Result<uint64_t>::fail(ErrorCode::IoError, msg);
        }
    } else {
        if (!SDL_PutAudioStreamData(stream, buffer.samples.data(), static_cast<int>(nbytes))) {
            const std::string msg = std::string("SDL_PutAudioStreamData failed: ") + SDL_GetError();
            SDL_UnbindAudioStream(stream);
            SDL_DestroyAudioStream(stream);
            return Result<uint64_t>::fail(ErrorCode::IoError, msg);
        }
        (void)SDL_FlushAudioStream(stream);
    }

    const uint64_t vid = voice.id;
    impl_->voices.push_back(std::move(voice));
    return Result<uint64_t>::ok(vid);
}

Result<uint64_t> SdlAudioBackend::create_pcm_stream(uint32_t sample_rate, uint32_t channels,
                                                    float gain) {
    if (!impl_->initialized || impl_->device_id == 0) {
        return Result<uint64_t>::fail(ErrorCode::InternalError, "SdlAudioBackend not initialized");
    }
    if (sample_rate == 0u || channels == 0u || channels > 8u) {
        return Result<uint64_t>::fail(ErrorCode::InvalidArgument, "Invalid PCM stream format");
    }

    SDL_AudioSpec spec{};
    spec.format = SDL_AUDIO_F32;
    spec.channels = static_cast<int>(channels);
    spec.freq = static_cast<int>(sample_rate);

    SDL_AudioStream* stream = SDL_CreateAudioStream(&spec, nullptr);
    if (!stream) {
        return Result<uint64_t>::fail(ErrorCode::IoError,
                                      std::string("SDL_CreateAudioStream failed: ") + SDL_GetError());
    }
    (void)SDL_SetAudioStreamGain(stream, std::clamp(gain, 0.0f, 1.0f));
    if (!SDL_BindAudioStream(impl_->device_id, stream)) {
        const std::string msg = std::string("SDL_BindAudioStream failed: ") + SDL_GetError();
        SDL_DestroyAudioStream(stream);
        return Result<uint64_t>::fail(ErrorCode::IoError, msg);
    }

    Impl::Voice voice{};
    voice.id = impl_->next_voice_id++;
    voice.stream = stream;
    voice.channels = channels;
    voice.sample_rate = sample_rate;
    voice.is_stream = true;
    voice.loop = false;
    const uint64_t vid = voice.id;
    impl_->voices.push_back(std::move(voice));
    return Result<uint64_t>::ok(vid);
}

uint32_t SdlAudioBackend::stream_free_frames(uint64_t voice_id) const noexcept {
    if (!impl_->initialized || voice_id == 0u) return 0u;
    for (const auto& v : impl_->voices) {
        if (v.id == voice_id && v.is_stream && v.stream && v.channels > 0u) {
            const int queued_bytes = std::max(0, SDL_GetAudioStreamQueued(v.stream));
            const uint32_t frame_bytes = v.channels * static_cast<uint32_t>(sizeof(float));
            const uint32_t queued_frames = static_cast<uint32_t>(queued_bytes) / frame_bytes;
            if (queued_frames >= kStreamCapacityFrames) return 0u;
            return kStreamCapacityFrames - queued_frames;
        }
    }
    return 0u;
}

void SdlAudioBackend::push_pcm_stream_f32(uint64_t voice_id,
                                          std::span<const float> interleaved_samples) {
    if (!impl_->initialized || voice_id == 0u || interleaved_samples.empty()) return;
    for (const auto& v : impl_->voices) {
        if (v.id != voice_id || !v.is_stream || !v.stream || v.channels == 0u) continue;
        const uint32_t free_frames = stream_free_frames(voice_id);
        const size_t in_frames = interleaved_samples.size() / v.channels;
        const size_t take_frames = std::min(in_frames, static_cast<size_t>(free_frames));
        if (take_frames == 0u) return;
        const size_t nbytes = take_frames * v.channels * sizeof(float);
        (void)SDL_PutAudioStreamData(v.stream, interleaved_samples.data(), static_cast<int>(nbytes));
        return;
    }
}

void SdlAudioBackend::set_voice_gain(uint64_t voice_id, float gain) {
    if (!impl_->initialized || voice_id == 0u) return;
    const float clamped = std::clamp(gain, 0.0f, 1.0f);
    for (const auto& v : impl_->voices) {
        if (v.id == voice_id && v.stream) {
            (void)SDL_SetAudioStreamGain(v.stream, clamped);
            return;
        }
    }
}

void SdlAudioBackend::stop_voice(uint64_t voice_id) {
    if (!impl_ || voice_id == 0u) return;
    auto& voices = impl_->voices;
    for (auto it = voices.begin(); it != voices.end(); ++it) {
        if (it->id == voice_id) {
            Impl::destroy_voice_stream(*it);
            voices.erase(it);
            return;
        }
    }
}

void SdlAudioBackend::stop_all() {
    if (!impl_) return;
    for (auto& v : impl_->voices) {
        Impl::destroy_voice_stream(v);
    }
    impl_->voices.clear();
}

uint32_t SdlAudioBackend::active_voice_count() const noexcept {
    return static_cast<uint32_t>(impl_->voices.size());
}

} // namespace proscenia
