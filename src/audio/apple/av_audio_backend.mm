#include "unitas/audio/av_audio_backend.hpp"

#import <AVFoundation/AVFoundation.h>

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace unitas {

struct AVAudioEngineBackend::Impl {
    AVAudioEngine* engine = nil;
    std::vector<std::pair<uint64_t, AVAudioPlayerNode*>> active_nodes;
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

void AVAudioEngineBackend::set_voice_gain(uint64_t voice_id, float gain) {
    if (!impl_->initialized || voice_id == 0u) return;
    @autoreleasepool {
        const float clamped = std::clamp(gain, 0.0f, 1.0f);
        for (const auto& entry : impl_->active_nodes) {
            if (entry.first == voice_id) {
                entry.second.volume = clamped;
                break;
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
                break;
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
    }
}

uint32_t AVAudioEngineBackend::active_voice_count() const noexcept {
    return static_cast<uint32_t>(impl_->active_nodes.size());
}

} // namespace unitas
