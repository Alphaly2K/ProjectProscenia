#include "proscenia/audio/av_audio_backend.hpp"

#import <AVFoundation/AVFoundation.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

namespace proscenia {

struct AVAudioEngineBackend::Impl {
    struct StreamRing {
        uint32_t channels = 2;
        uint32_t capacity_frames = 65536u; // Power of two (~1.36 s @ 48 kHz).
        uint32_t mask = 65535u;
        std::vector<float> buf;
        std::atomic<uint64_t> read_frame{0};
        std::atomic<uint64_t> write_frame{0};
        std::atomic<float> gain{1.0f};
        std::atomic<bool> active{true};
    };
    struct StreamVoice {
        uint64_t id = 0;
        AVAudioSourceNode* node = nil;
        std::shared_ptr<StreamRing> ring;
    };
    AVAudioEngine* engine = nil;
    std::vector<std::pair<uint64_t, AVAudioPlayerNode*>> active_nodes;
    std::vector<StreamVoice> stream_nodes;
    uint64_t next_voice_id = 1;
    bool initialized = false;
};

AVAudioEngineBackend::AVAudioEngineBackend() : impl_(std::make_unique<Impl>()) {}

AVAudioEngineBackend::~AVAudioEngineBackend() {
    shutdown();
}

Result<void> AVAudioEngineBackend::initialize() {
    if (impl_->initialized) {
        return Result<void>::ok();
    }
    @autoreleasepool {
        impl_->engine = [[AVAudioEngine alloc] init];
        if (!impl_->engine) {
            return Result<void>::fail(ErrorCode::InternalError,
                                      "Failed to allocate AVAudioEngine");
        }
        // Pre-touch mainMixerNode so graph construction succeeds even before first voice.
        (void)impl_->engine.mainMixerNode;
        impl_->initialized = true;
    }
    return Result<void>::ok();
}

void AVAudioEngineBackend::update(float) {
    if (!impl_->initialized) return;
    @autoreleasepool {
        auto& nodes = impl_->active_nodes;
        nodes.erase(std::remove_if(nodes.begin(), nodes.end(),
                                   [this](const std::pair<uint64_t, AVAudioPlayerNode*>& entry) {
                                       if (!entry.second.playing) {
                                           [impl_->engine detachNode:entry.second];
                                           return true;
                                       }
                                       return false;
                                   }),
                    nodes.end());
    }
}

void AVAudioEngineBackend::shutdown() {
    if (!impl_ || !impl_->initialized) return;
    @autoreleasepool {
        stop_all();
        if (impl_->engine && impl_->engine.running) {
            [impl_->engine stop];
        }
        impl_->engine = nil;
        impl_->initialized = false;
    }
}

Result<uint64_t> AVAudioEngineBackend::play_pcm_s16(const PcmAudioBuffer& buffer) {
    if (!impl_->initialized) {
        return Result<uint64_t>::fail(ErrorCode::InternalError,
                                      "AVAudioEngineBackend not initialized");
    }
    if (buffer.sample_rate == 0u || buffer.channels == 0u || buffer.channels > 8u ||
        buffer.samples.empty() || (buffer.samples.size() % buffer.channels) != 0u) {
        return Result<uint64_t>::fail(ErrorCode::InvalidArgument, "Invalid PCM audio buffer");
    }

    const AVAudioFrameCount frames =
        static_cast<AVAudioFrameCount>(buffer.samples.size() / buffer.channels);
    @autoreleasepool {
        AVAudioFormat* fmt = [[AVAudioFormat alloc]
            initWithCommonFormat:AVAudioPCMFormatFloat32
                      sampleRate:static_cast<double>(buffer.sample_rate)
                        channels:static_cast<AVAudioChannelCount>(buffer.channels)
                     interleaved:NO];
        AVAudioPCMBuffer* pcm = [[AVAudioPCMBuffer alloc] initWithPCMFormat:fmt
                                                              frameCapacity:frames];
        if (!fmt || !pcm) {
            return Result<uint64_t>::fail(ErrorCode::InternalError,
                                          "Failed to allocate AVAudioPCMBuffer");
        }
        pcm.frameLength = frames;
        constexpr float kScale = 1.0f / 32768.0f;
        for (uint32_t ch = 0; ch < buffer.channels; ++ch) {
            float* dst = pcm.floatChannelData[ch];
            for (AVAudioFrameCount i = 0; i < frames; ++i) {
                dst[i] = static_cast<float>(buffer.samples[static_cast<size_t>(i) * buffer.channels + ch]) *
                         kScale;
            }
        }

        AVAudioPlayerNode* node = [[AVAudioPlayerNode alloc] init];
        node.volume = std::clamp(buffer.gain, 0.0f, 1.0f);
        [impl_->engine attachNode:node];
        [impl_->engine connect:node to:impl_->engine.mainMixerNode format:fmt];

        if (!impl_->engine.running) {
            NSError* err = nil;
            if (![impl_->engine startAndReturnError:&err]) {
                [impl_->engine detachNode:node];
                const std::string msg =
                    err ? err.localizedDescription.UTF8String : "AVAudioEngine start failed";
                return Result<uint64_t>::fail(ErrorCode::IoError, msg);
            }
        }

        const AVAudioPlayerNodeBufferOptions opts =
            buffer.loop ? AVAudioPlayerNodeBufferLoops : 0;
        [node scheduleBuffer:pcm atTime:nil options:opts completionHandler:nil];
        [node play];
        const uint64_t vid = impl_->next_voice_id++;
        impl_->active_nodes.emplace_back(vid, node);
        return Result<uint64_t>::ok(vid);
    }
}

Result<uint64_t> AVAudioEngineBackend::create_pcm_stream(uint32_t sample_rate,
                                                          uint32_t channels, float gain) {
    if (!impl_->initialized) {
        return Result<uint64_t>::fail(ErrorCode::InternalError,
                                      "AVAudioEngineBackend not initialized");
    }
    if (sample_rate == 0u || channels == 0u || channels > 8u) {
        return Result<uint64_t>::fail(ErrorCode::InvalidArgument, "Invalid PCM stream format");
    }
    @autoreleasepool {
        AVAudioFormat* fmt = [[AVAudioFormat alloc]
            initWithCommonFormat:AVAudioPCMFormatFloat32
                      sampleRate:static_cast<double>(sample_rate)
                        channels:static_cast<AVAudioChannelCount>(channels)
                     interleaved:NO];
        if (!fmt) {
            return Result<uint64_t>::fail(ErrorCode::InternalError,
                                          "Failed to allocate AVAudioFormat");
        }
        auto ring = std::make_shared<Impl::StreamRing>();
        ring->channels = channels;
        ring->capacity_frames = 65536u;
        ring->mask = ring->capacity_frames - 1u;
        ring->buf.assign(static_cast<size_t>(ring->capacity_frames) * channels, 0.0f);
        ring->gain.store(std::clamp(gain, 0.0f, 1.0f), std::memory_order_relaxed);
        ring->active.store(true, std::memory_order_relaxed);

        AVAudioSourceNode* node = [[AVAudioSourceNode alloc]
            initWithFormat:fmt
               renderBlock:^OSStatus(BOOL* isSilence, const AudioTimeStamp*,
                                     AVAudioFrameCount frameCount,
                                     AudioBufferList* outputData) {
                 if (!outputData || !ring->active.load(std::memory_order_acquire)) {
                     if (isSilence) *isSilence = YES;
                     if (outputData) {
                         for (UInt32 b = 0; b < outputData->mNumberBuffers; ++b) {
                             if (outputData->mBuffers[b].mData &&
                                 outputData->mBuffers[b].mDataByteSize > 0) {
                                 std::memset(outputData->mBuffers[b].mData, 0,
                                             outputData->mBuffers[b].mDataByteSize);
                             }
                         }
                     }
                     return noErr;
                 }
                 const uint64_t r = ring->read_frame.load(std::memory_order_relaxed);
                 const uint64_t w = ring->write_frame.load(std::memory_order_acquire);
                 const uint64_t avail = (w > r) ? (w - r) : 0u;
                 const uint32_t take = static_cast<uint32_t>(
                     std::min<uint64_t>(avail, static_cast<uint64_t>(frameCount)));
                 const float g = ring->gain.load(std::memory_order_relaxed);
                 const uint32_t nch = ring->channels;
                 const uint32_t mask = ring->mask;
                 const float* src_base = ring->buf.data();

                 if (take == 0u && isSilence) *isSilence = YES;
                 for (UInt32 ch = 0; ch < outputData->mNumberBuffers; ++ch) {
                     float* dst = static_cast<float*>(outputData->mBuffers[ch].mData);
                     if (!dst) continue;
                     if (ch < nch) {
                         for (uint32_t i = 0; i < take; ++i) {
                             const size_t idx =
                                 static_cast<size_t>((static_cast<uint32_t>(r) + i) & mask) * nch +
                                 ch;
                             dst[i] = src_base[idx] * g;
                         }
                         if (take < frameCount) {
                             std::memset(dst + take, 0,
                                         static_cast<size_t>(frameCount - take) * sizeof(float));
                         }
                     } else {
                         std::memset(dst, 0, static_cast<size_t>(frameCount) * sizeof(float));
                     }
                 }
                 ring->read_frame.store(r + take, std::memory_order_release);
                 return noErr;
               }];
        if (!node) {
            return Result<uint64_t>::fail(ErrorCode::InternalError,
                                          "Failed to allocate AVAudioSourceNode");
        }
        [impl_->engine attachNode:node];
        [impl_->engine connect:node to:impl_->engine.mainMixerNode format:fmt];
        if (!impl_->engine.running) {
            NSError* err = nil;
            if (![impl_->engine startAndReturnError:&err]) {
                [impl_->engine detachNode:node];
                const std::string msg =
                    err ? err.localizedDescription.UTF8String : "AVAudioEngine start failed";
                return Result<uint64_t>::fail(ErrorCode::IoError, msg);
            }
        }
        const uint64_t vid = impl_->next_voice_id++;
        impl_->stream_nodes.push_back(Impl::StreamVoice{vid, node, std::move(ring)});
        return Result<uint64_t>::ok(vid);
    }
}

uint32_t AVAudioEngineBackend::stream_free_frames(uint64_t voice_id) const noexcept {
    if (!impl_->initialized || voice_id == 0u) return 0u;
    for (const auto& sv : impl_->stream_nodes) {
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

void AVAudioEngineBackend::push_pcm_stream_f32(uint64_t voice_id,
                                               std::span<const float> interleaved_samples) {
    if (!impl_->initialized || voice_id == 0u || interleaved_samples.empty()) return;
    for (const auto& sv : impl_->stream_nodes) {
        if (sv.id != voice_id || !sv.ring) continue;
        const uint32_t nch = sv.ring->channels;
        const uint64_t in_frames = interleaved_samples.size() / nch;
        if (in_frames == 0u) return;
        const uint64_t w = sv.ring->write_frame.load(std::memory_order_relaxed);
        const uint64_t r = sv.ring->read_frame.load(std::memory_order_acquire);
        const uint64_t used = (w >= r) ? (w - r) : 0u;
        const uint64_t free_f =
            (used < sv.ring->capacity_frames) ? (sv.ring->capacity_frames - used) : 0u;
        const uint64_t n = std::min(in_frames, free_f);
        const uint32_t mask = sv.ring->mask;
        float* dst_base = sv.ring->buf.data();
        const float* src = interleaved_samples.data();
        for (uint64_t i = 0; i < n; ++i) {
            const size_t dst_off =
                static_cast<size_t>((static_cast<uint32_t>(w + i)) & mask) * nch;
            std::memcpy(dst_base + dst_off, src + i * nch, static_cast<size_t>(nch) * sizeof(float));
        }
        sv.ring->write_frame.store(w + n, std::memory_order_release);
        return;
    }
}

void AVAudioEngineBackend::set_voice_gain(uint64_t voice_id, float gain) {
    if (!impl_->initialized || voice_id == 0u) return;
    @autoreleasepool {
        const float clamped = std::clamp(gain, 0.0f, 1.0f);
        for (const auto& entry : impl_->active_nodes) {
            if (entry.first == voice_id) {
                entry.second.volume = clamped;
                return;
            }
        }
        for (const auto& sv : impl_->stream_nodes) {
            if (sv.id == voice_id && sv.ring) {
                sv.ring->gain.store(clamped, std::memory_order_relaxed);
                return;
            }
        }
    }
}

void AVAudioEngineBackend::stop_voice(uint64_t voice_id) {
    if (!impl_->initialized || voice_id == 0u) return;
    @autoreleasepool {
        auto& nodes = impl_->active_nodes;
        for (auto it = nodes.begin(); it != nodes.end(); ++it) {
            if (it->first == voice_id) {
                [it->second stop];
                [impl_->engine detachNode:it->second];
                nodes.erase(it);
                return;
            }
        }
        auto& snodes = impl_->stream_nodes;
        for (auto it = snodes.begin(); it != snodes.end(); ++it) {
            if (it->id == voice_id) {
                if (it->ring) it->ring->active.store(false, std::memory_order_release);
                if (it->node) [impl_->engine detachNode:it->node];
                snodes.erase(it);
                return;
            }
        }
    }
}

void AVAudioEngineBackend::stop_all() {
    if (!impl_->initialized) return;
    @autoreleasepool {
        for (const auto& entry : impl_->active_nodes) {
            [entry.second stop];
            [impl_->engine detachNode:entry.second];
        }
        impl_->active_nodes.clear();
        for (const auto& sv : impl_->stream_nodes) {
            if (sv.ring) sv.ring->active.store(false, std::memory_order_release);
            if (sv.node) [impl_->engine detachNode:sv.node];
        }
        impl_->stream_nodes.clear();
    }
}

uint32_t AVAudioEngineBackend::active_voice_count() const noexcept {
    return static_cast<uint32_t>(impl_->active_nodes.size() + impl_->stream_nodes.size());
}

} // namespace proscenia
