#include "proscenia/audio/aaudio_backend.hpp"

#include <aaudio/AAudio.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

namespace proscenia {

namespace {

constexpr uint32_t kDefaultSampleRate = 48000u;
constexpr uint32_t kDefaultChannels = 2u;
constexpr uint32_t kStreamCapacityFrames = 65536u; // Power of two (~1.36 s @ 48 kHz).

struct PcmVoice {
    uint64_t id = 0;
    uint32_t sample_rate = kDefaultSampleRate;
    uint32_t channels = 1;
    std::vector<float> samples; // Interleaved float32 normalized to [-1, 1].
    double frame_pos = 0.0;
    bool loop = false;
    std::atomic<float> gain{1.0f};
    std::atomic<bool> finished{false};
};

struct StreamRing {
    uint32_t sample_rate = kDefaultSampleRate;
    uint32_t channels = 2;
    uint32_t capacity_frames = kStreamCapacityFrames;
    uint32_t mask = kStreamCapacityFrames - 1u;
    std::vector<float> buf;
    std::atomic<uint64_t> read_frame{0};
    std::atomic<uint64_t> write_frame{0};
    std::atomic<float> gain{1.0f};
    std::atomic<bool> active{true};
    double frac_pos = 0.0;
};

struct StreamVoice {
    uint64_t id = 0;
    std::shared_ptr<StreamRing> ring;
};

void sample_channel_pair(const float* frame_ptr, uint32_t channels, float& out_l,
                         float& out_r) noexcept {
    if (channels == 1u) {
        out_l = frame_ptr[0];
        out_r = frame_ptr[0];
    } else {
        out_l = frame_ptr[0];
        out_r = frame_ptr[1];
    }
}

} // namespace

struct AAudioBackend::Impl {
    AAudioStream* stream = nullptr;
    uint32_t out_sample_rate = kDefaultSampleRate;
    uint32_t out_channels = kDefaultChannels;
    uint64_t next_voice_id = 1;
    bool initialized = false;
    std::atomic<bool> needs_restart{false};

    mutable std::mutex mutex;
    std::vector<std::unique_ptr<PcmVoice>> pcm_voices;
    std::vector<StreamVoice> stream_voices;

    static aaudio_data_callback_result_t on_audio_data(AAudioStream*, void* user_data,
                                                       void* audio_data, int32_t num_frames) {
        auto* self = static_cast<Impl*>(user_data);
        auto* out = static_cast<float*>(audio_data);
        if (!self || !out || num_frames <= 0) {
            return AAUDIO_CALLBACK_RESULT_CONTINUE;
        }
        const uint32_t frames = static_cast<uint32_t>(num_frames);
        const uint32_t out_ch = self->out_channels;
        std::memset(out, 0, static_cast<size_t>(frames) * out_ch * sizeof(float));

        // Never block the real-time callback thread if the UI thread holds mutex momentarily.
        std::unique_lock<std::mutex> lock(self->mutex, std::try_to_lock);
        if (!lock.owns_lock()) {
            return AAUDIO_CALLBACK_RESULT_CONTINUE;
        }

        const double out_sr = static_cast<double>(std::max<uint32_t>(1u, self->out_sample_rate));

        for (auto& v : self->pcm_voices) {
            if (!v || v->finished.load(std::memory_order_relaxed)) continue;
            const size_t total_frames = v->samples.size() / v->channels;
            if (total_frames == 0u) {
                v->finished.store(true, std::memory_order_relaxed);
                continue;
            }
            const float g = v->gain.load(std::memory_order_relaxed);
            const double step = static_cast<double>(v->sample_rate) / out_sr;
            for (uint32_t i = 0; i < frames; ++i) {
                if (v->frame_pos >= static_cast<double>(total_frames)) {
                    if (v->loop) {
                        v->frame_pos -= static_cast<double>(total_frames) *
                                        static_cast<double>(static_cast<uint64_t>(
                                            v->frame_pos / static_cast<double>(total_frames)));
                    } else {
                        v->finished.store(true, std::memory_order_relaxed);
                        break;
                    }
                }
                const size_t idx0 = static_cast<size_t>(v->frame_pos) % total_frames;
                const size_t idx1 =
                    v->loop ? ((idx0 + 1u) % total_frames) : std::min(idx0 + 1u, total_frames - 1u);
                const float frac = static_cast<float>(v->frame_pos - static_cast<double>(
                                                                         static_cast<size_t>(v->frame_pos)));
                float l0 = 0.0f, r0 = 0.0f, l1 = 0.0f, r1 = 0.0f;
                sample_channel_pair(v->samples.data() + idx0 * v->channels, v->channels, l0, r0);
                sample_channel_pair(v->samples.data() + idx1 * v->channels, v->channels, l1, r1);
                const float l = (l0 + (l1 - l0) * frac) * g;
                const float r = (r0 + (r1 - r0) * frac) * g;
                const size_t dst = static_cast<size_t>(i) * out_ch;
                if (out_ch == 1u) {
                    out[dst] += 0.5f * (l + r);
                } else {
                    out[dst] += l;
                    out[dst + 1u] += r;
                }
                v->frame_pos += step;
            }
        }

        for (auto& sv : self->stream_voices) {
            if (!sv.ring || !sv.ring->active.load(std::memory_order_acquire)) continue;
            auto& ring = *sv.ring;
            const uint32_t nch = ring.channels;
            const uint32_t mask = ring.mask;
            const float g = ring.gain.load(std::memory_order_relaxed);
            const double step = static_cast<double>(ring.sample_rate) / out_sr;
            uint64_t r = ring.read_frame.load(std::memory_order_relaxed);
            const uint64_t w = ring.write_frame.load(std::memory_order_acquire);

            for (uint32_t i = 0; i < frames; ++i) {
                if (r >= w) break;
                const size_t off0 = static_cast<size_t>(static_cast<uint32_t>(r) & mask) * nch;
                const size_t off1 =
                    (r + 1u < w) ? (static_cast<size_t>(static_cast<uint32_t>(r + 1u) & mask) * nch)
                                 : off0;
                const float frac = static_cast<float>(ring.frac_pos);
                float l0 = 0.0f, r0 = 0.0f, l1 = 0.0f, r1 = 0.0f;
                sample_channel_pair(ring.buf.data() + off0, nch, l0, r0);
                sample_channel_pair(ring.buf.data() + off1, nch, l1, r1);
                const float l = (l0 + (l1 - l0) * frac) * g;
                const float r_val = (r0 + (r1 - r0) * frac) * g;
                const size_t dst = static_cast<size_t>(i) * out_ch;
                if (out_ch == 1u) {
                    out[dst] += 0.5f * (l + r_val);
                } else {
                    out[dst] += l;
                    out[dst + 1u] += r_val;
                }
                ring.frac_pos += step;
                const uint64_t advance = static_cast<uint64_t>(ring.frac_pos);
                if (advance > 0u) {
                    ring.frac_pos -= static_cast<double>(advance);
                    r = std::min<uint64_t>(w, r + advance);
                }
            }
            ring.read_frame.store(r, std::memory_order_release);
        }

        const size_t total_samples = static_cast<size_t>(frames) * out_ch;
        for (size_t i = 0; i < total_samples; ++i) {
            out[i] = std::clamp(out[i], -1.0f, 1.0f);
        }
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    static void on_audio_error(AAudioStream*, void* user_data, aaudio_result_t error) {
        auto* self = static_cast<Impl*>(user_data);
        if (!self) return;
        if (error == AAUDIO_ERROR_DISCONNECTED) {
            self->needs_restart.store(true, std::memory_order_release);
        }
    }

    Result<void> open_stream() {
        AAudioStreamBuilder* builder = nullptr;
        aaudio_result_t res = AAudio_createStreamBuilder(&builder);
        if (res != AAUDIO_OK || !builder) {
            return Result<void>::fail(ErrorCode::InternalError,
                                      "AAudio_createStreamBuilder failed");
        }
        AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
        AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
        AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
        AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
        AAudioStreamBuilder_setSampleRate(builder, static_cast<int32_t>(kDefaultSampleRate));
        AAudioStreamBuilder_setChannelCount(builder, static_cast<int32_t>(kDefaultChannels));
        AAudioStreamBuilder_setDataCallback(builder, &Impl::on_audio_data, this);
        AAudioStreamBuilder_setErrorCallback(builder, &Impl::on_audio_error, this);

        AAudioStream* opened = nullptr;
        res = AAudioStreamBuilder_openStream(builder, &opened);
        AAudioStreamBuilder_delete(builder);
        if (res != AAUDIO_OK || !opened) {
            return Result<void>::fail(ErrorCode::IoError,
                                      std::string("AAudio openStream failed: ") +
                                          AAudio_convertResultToText(res));
        }
        if (AAudioStream_getFormat(opened) != AAUDIO_FORMAT_PCM_FLOAT) {
            AAudioStream_close(opened);
            return Result<void>::fail(ErrorCode::Unsupported,
                                      "AAudio stream did not grant PCM_FLOAT format");
        }
        const int32_t sr = AAudioStream_getSampleRate(opened);
        const int32_t ch = AAudioStream_getChannelCount(opened);
        out_sample_rate = sr > 0 ? static_cast<uint32_t>(sr) : kDefaultSampleRate;
        out_channels = ch > 0 ? static_cast<uint32_t>(ch) : kDefaultChannels;

        res = AAudioStream_requestStart(opened);
        if (res != AAUDIO_OK) {
            AAudioStream_close(opened);
            return Result<void>::fail(ErrorCode::IoError,
                                      std::string("AAudio requestStart failed: ") +
                                          AAudio_convertResultToText(res));
        }
        stream = opened;
        needs_restart.store(false, std::memory_order_release);
        return Result<void>::ok();
    }

    void close_stream() {
        if (!stream) return;
        AAudioStream_requestStop(stream);
        AAudioStream_close(stream);
        stream = nullptr;
    }
};

AAudioBackend::AAudioBackend() : impl_(std::make_unique<Impl>()) {}
AAudioBackend::~AAudioBackend() { shutdown(); }

Result<void> AAudioBackend::initialize() {
    if (impl_->initialized) {
        return Result<void>::ok();
    }
    if (auto r = impl_->open_stream(); !r) {
        return r;
    }
    impl_->initialized = true;
    return Result<void>::ok();
}

void AAudioBackend::update(float) {
    if (!impl_->initialized) return;
    if (impl_->needs_restart.exchange(false, std::memory_order_acq_rel)) {
        impl_->close_stream();
        (void)impl_->open_stream();
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto& voices = impl_->pcm_voices;
    voices.erase(std::remove_if(voices.begin(), voices.end(),
                                [](const std::unique_ptr<PcmVoice>& v) {
                                    return !v || v->finished.load(std::memory_order_relaxed);
                                }),
                 voices.end());
}

void AAudioBackend::shutdown() {
    if (!impl_ || !impl_->initialized) return;
    impl_->close_stream();
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->pcm_voices.clear();
        for (auto& sv : impl_->stream_voices) {
            if (sv.ring) sv.ring->active.store(false, std::memory_order_release);
        }
        impl_->stream_voices.clear();
    }
    impl_->initialized = false;
}

Result<uint64_t> AAudioBackend::play_pcm_s16(const PcmAudioBuffer& buffer) {
    if (!impl_->initialized) {
        return Result<uint64_t>::fail(ErrorCode::InternalError, "AAudioBackend not initialized");
    }
    if (buffer.sample_rate == 0u || buffer.channels == 0u || buffer.channels > 8u ||
        buffer.samples.empty() || (buffer.samples.size() % buffer.channels) != 0u) {
        return Result<uint64_t>::fail(ErrorCode::InvalidArgument, "Invalid PCM audio buffer");
    }

    auto voice = std::make_unique<PcmVoice>();
    voice->sample_rate = buffer.sample_rate;
    voice->channels = buffer.channels;
    voice->loop = buffer.loop;
    voice->gain.store(std::clamp(buffer.gain, 0.0f, 1.0f), std::memory_order_relaxed);
    voice->samples.resize(buffer.samples.size());
    constexpr float kScale = 1.0f / 32768.0f;
    for (size_t i = 0; i < buffer.samples.size(); ++i) {
        voice->samples[i] = static_cast<float>(buffer.samples[i]) * kScale;
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    const uint64_t vid = impl_->next_voice_id++;
    voice->id = vid;
    impl_->pcm_voices.push_back(std::move(voice));
    return Result<uint64_t>::ok(vid);
}

Result<uint64_t> AAudioBackend::create_pcm_stream(uint32_t sample_rate, uint32_t channels,
                                                  float gain) {
    if (!impl_->initialized) {
        return Result<uint64_t>::fail(ErrorCode::InternalError, "AAudioBackend not initialized");
    }
    if (sample_rate == 0u || channels == 0u || channels > 8u) {
        return Result<uint64_t>::fail(ErrorCode::InvalidArgument, "Invalid PCM stream format");
    }

    auto ring = std::make_shared<StreamRing>();
    ring->sample_rate = sample_rate;
    ring->channels = channels;
    ring->capacity_frames = kStreamCapacityFrames;
    ring->mask = kStreamCapacityFrames - 1u;
    ring->buf.assign(static_cast<size_t>(kStreamCapacityFrames) * channels, 0.0f);
    ring->gain.store(std::clamp(gain, 0.0f, 1.0f), std::memory_order_relaxed);
    ring->active.store(true, std::memory_order_relaxed);

    std::lock_guard<std::mutex> lock(impl_->mutex);
    const uint64_t vid = impl_->next_voice_id++;
    impl_->stream_voices.push_back(StreamVoice{vid, std::move(ring)});
    return Result<uint64_t>::ok(vid);
}

uint32_t AAudioBackend::stream_free_frames(uint64_t voice_id) const noexcept {
    if (!impl_->initialized || voice_id == 0u) return 0u;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (const auto& sv : impl_->stream_voices) {
        if (sv.id == voice_id && sv.ring) {
            const uint64_t w = sv.ring->write_frame.load(std::memory_order_relaxed);
            const uint64_t r = sv.ring->read_frame.load(std::memory_order_acquire);
            const uint64_t used = (w >= r) ? (w - r) : 0u;
            if (used >= sv.ring->capacity_frames) return 0u;
            return static_cast<uint32_t>(sv.ring->capacity_frames - used);
        }
    }
    return 0u;
}

void AAudioBackend::push_pcm_stream_f32(uint64_t voice_id,
                                        std::span<const float> interleaved_samples) {
    if (!impl_->initialized || voice_id == 0u || interleaved_samples.empty()) return;
    std::shared_ptr<StreamRing> ring;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        for (const auto& sv : impl_->stream_voices) {
            if (sv.id == voice_id) {
                ring = sv.ring;
                break;
            }
        }
    }
    if (!ring) return;
    const uint32_t nch = ring->channels;
    const uint64_t in_frames = interleaved_samples.size() / nch;
    if (in_frames == 0u) return;
    const uint64_t w = ring->write_frame.load(std::memory_order_relaxed);
    const uint64_t r = ring->read_frame.load(std::memory_order_acquire);
    const uint64_t used = (w >= r) ? (w - r) : 0u;
    const uint64_t free_f =
        (used < ring->capacity_frames) ? (ring->capacity_frames - used) : 0u;
    const uint64_t n = std::min(in_frames, free_f);
    const uint32_t mask = ring->mask;
    float* dst_base = ring->buf.data();
    const float* src = interleaved_samples.data();
    for (uint64_t i = 0; i < n; ++i) {
        const size_t dst_off =
            static_cast<size_t>(static_cast<uint32_t>(w + i) & mask) * nch;
        std::memcpy(dst_base + dst_off, src + i * nch, static_cast<size_t>(nch) * sizeof(float));
    }
    ring->write_frame.store(w + n, std::memory_order_release);
}

void AAudioBackend::set_voice_gain(uint64_t voice_id, float gain) {
    if (!impl_->initialized || voice_id == 0u) return;
    const float clamped = std::clamp(gain, 0.0f, 1.0f);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (const auto& v : impl_->pcm_voices) {
        if (v && v->id == voice_id) {
            v->gain.store(clamped, std::memory_order_relaxed);
            return;
        }
    }
    for (const auto& sv : impl_->stream_voices) {
        if (sv.id == voice_id && sv.ring) {
            sv.ring->gain.store(clamped, std::memory_order_relaxed);
            return;
        }
    }
}

void AAudioBackend::stop_voice(uint64_t voice_id) {
    if (!impl_->initialized || voice_id == 0u) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto& pv = impl_->pcm_voices;
    for (auto it = pv.begin(); it != pv.end(); ++it) {
        if (*it && (*it)->id == voice_id) {
            pv.erase(it);
            return;
        }
    }
    auto& sv = impl_->stream_voices;
    for (auto it = sv.begin(); it != sv.end(); ++it) {
        if (it->id == voice_id) {
            if (it->ring) it->ring->active.store(false, std::memory_order_release);
            sv.erase(it);
            return;
        }
    }
}

void AAudioBackend::stop_all() {
    if (!impl_->initialized) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->pcm_voices.clear();
    for (auto& sv : impl_->stream_voices) {
        if (sv.ring) sv.ring->active.store(false, std::memory_order_release);
    }
    impl_->stream_voices.clear();
}

uint32_t AAudioBackend::active_voice_count() const noexcept {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return static_cast<uint32_t>(impl_->pcm_voices.size() + impl_->stream_voices.size());
}

} // namespace proscenia
