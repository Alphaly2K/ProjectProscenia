#pragma once

#include "proscenia/core/result.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace proscenia {

struct VideoStreamInfo {
    uint32_t width = 0;
    uint32_t height = 0;
    double fps = 0.0;
    double duration_sec = 0.0;
    uint64_t frame_count = 0;
    bool has_audio = false;
    uint32_t audio_sample_rate = 0;
    uint32_t audio_channels = 0;
};

struct VideoByteSource {
    uint64_t total_size = 0;
    std::function<size_t(uint64_t offset, uint8_t* dst, size_t len)> read_at;
};

// Abstract cross-platform video decoder boundary (optional FFmpeg backend or null stub).
// Zero FFmpeg or OS media headers are exposed here.
class VideoDecoder {
public:
    virtual ~VideoDecoder() = default;

    [[nodiscard]] static bool is_available() noexcept;
    [[nodiscard]] static std::unique_ptr<VideoDecoder> create();

    [[nodiscard]] virtual std::string_view backend_name() const noexcept = 0;
    [[nodiscard]] virtual Result<VideoStreamInfo> open_file(const std::string& path_utf8) = 0;
    [[nodiscard]] virtual Result<VideoStreamInfo> open_stream(VideoByteSource source,
                                                              const std::string& hint_name = {}) = 0;
    virtual void close() = 0;
    [[nodiscard]] virtual bool is_open() const noexcept = 0;
    [[nodiscard]] virtual const VideoStreamInfo& info() const noexcept = 0;

    [[nodiscard]] virtual Result<void> seek(double time_sec) = 0;
    [[nodiscard]] virtual bool decode_first_frame(std::vector<uint8_t>& out_rgba,
                                                  uint32_t& out_w, uint32_t& out_h,
                                                  int64_t& out_frame_index) = 0;
    [[nodiscard]] virtual bool step_to_time(double target_time_sec,
                                            std::vector<uint8_t>& out_rgba,
                                            uint32_t& out_w, uint32_t& out_h,
                                            int64_t& out_frame_index, bool& out_eof) = 0;
    [[nodiscard]] virtual bool step_one_frame(std::vector<uint8_t>& out_rgba,
                                              uint32_t& out_w, uint32_t& out_h,
                                              int64_t& out_frame_index, double& out_pts_sec,
                                              bool& out_eof) = 0;
    [[nodiscard]] virtual size_t pop_audio_f32(std::vector<float>& out_interleaved,
                                               size_t max_frames) = 0;
    virtual void clear_audio_queue() = 0;
};

} // namespace proscenia
