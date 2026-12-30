#include "proscenia/video/video_decoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>
#include <libavutil/version.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace proscenia {

namespace {

constexpr int kAvioBufferSize = 65536;

std::string av_err_string(int errnum) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(errnum, buf, sizeof(buf));
    return std::string(buf);
}

struct AvioStreamState {
    VideoByteSource source;
    uint64_t pos = 0;
};

int avio_read_packet(void* opaque, uint8_t* buf, int buf_size) {
    auto* st = static_cast<AvioStreamState*>(opaque);
    if (!st || !st->source.read_at || buf_size <= 0) return AVERROR_EOF;
    if (st->source.total_size > 0u && st->pos >= st->source.total_size) {
        return AVERROR_EOF;
    }
    const size_t n = st->source.read_at(st->pos, buf, static_cast<size_t>(buf_size));
    if (n == 0u) return AVERROR_EOF;
    st->pos += static_cast<uint64_t>(n);
    return static_cast<int>(n);
}

int64_t avio_seek_stream(void* opaque, int64_t offset, int whence) {
    auto* st = static_cast<AvioStreamState*>(opaque);
    if (!st) return AVERROR(EINVAL);
    if (whence == AVSEEK_SIZE) {
        return (st->source.total_size > 0u &&
                st->source.total_size <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
                   ? static_cast<int64_t>(st->source.total_size)
                   : AVERROR(ENOSYS);
    }
    const int base_whence = whence & ~AVSEEK_FORCE;
    int64_t target = 0;
    switch (base_whence) {
        case SEEK_SET:
            target = offset;
            break;
        case SEEK_CUR:
            target = static_cast<int64_t>(st->pos) + offset;
            break;
        case SEEK_END:
            if (st->source.total_size == 0u) return AVERROR(ENOSYS);
            target = static_cast<int64_t>(st->source.total_size) + offset;
            break;
        default:
            return AVERROR(EINVAL);
    }
    if (target < 0) return AVERROR(EINVAL);
    if (st->source.total_size > 0u &&
        static_cast<uint64_t>(target) > st->source.total_size) {
        target = static_cast<int64_t>(st->source.total_size);
    }
    st->pos = static_cast<uint64_t>(target);
    return target;
}

AVPixelFormat normalize_pix_fmt(AVPixelFormat fmt, bool& out_full_range) noexcept {
    out_full_range = false;
    switch (fmt) {
        case AV_PIX_FMT_YUVJ420P:
            out_full_range = true;
            return AV_PIX_FMT_YUV420P;
        case AV_PIX_FMT_YUVJ422P:
            out_full_range = true;
            return AV_PIX_FMT_YUV422P;
        case AV_PIX_FMT_YUVJ444P:
            out_full_range = true;
            return AV_PIX_FMT_YUV444P;
        case AV_PIX_FMT_YUVJ440P:
            out_full_range = true;
            return AV_PIX_FMT_YUV440P;
        default:
            return fmt;
    }
}

class FfmpegVideoDecoder final : public VideoDecoder {
public:
    FfmpegVideoDecoder() = default;
    ~FfmpegVideoDecoder() override { close(); }

    FfmpegVideoDecoder(const FfmpegVideoDecoder&) = delete;
    FfmpegVideoDecoder& operator=(const FfmpegVideoDecoder&) = delete;

    [[nodiscard]] std::string_view backend_name() const noexcept override { return "ffmpeg"; }

    [[nodiscard]] Result<VideoStreamInfo> open_file(const std::string& path_utf8) override {
        close();
        if (path_utf8.empty()) {
            return Result<VideoStreamInfo>::fail(ErrorCode::InvalidArgument, "Empty video path");
        }
        int err = avformat_open_input(&fmt_ctx_, path_utf8.c_str(), nullptr, nullptr);
        if (err < 0) {
            close();
            return Result<VideoStreamInfo>::fail(
                ErrorCode::IoError,
                "avformat_open_input failed for '" + path_utf8 + "': " + av_err_string(err));
        }
        return init_streams();
    }

    [[nodiscard]] Result<VideoStreamInfo> open_stream(VideoByteSource source,
                                                      const std::string& hint_name) override {
        close();
        if (!source.read_at) {
            return Result<VideoStreamInfo>::fail(ErrorCode::InvalidArgument,
                                                 "VideoByteSource missing read_at");
        }
        stream_state_ = std::make_unique<AvioStreamState>();
        stream_state_->source = std::move(source);
        stream_state_->pos = 0;

        auto* avio_buf = static_cast<uint8_t*>(av_malloc(kAvioBufferSize));
        if (!avio_buf) {
            close();
            return Result<VideoStreamInfo>::fail(ErrorCode::InternalError,
                                                 "Failed allocating AVIO buffer");
        }
        avio_ctx_ = avio_alloc_context(avio_buf, kAvioBufferSize, 0, stream_state_.get(),
                                       &avio_read_packet, nullptr, &avio_seek_stream);
        if (!avio_ctx_) {
            av_free(avio_buf);
            close();
            return Result<VideoStreamInfo>::fail(ErrorCode::InternalError,
                                                 "avio_alloc_context failed");
        }
        fmt_ctx_ = avformat_alloc_context();
        if (!fmt_ctx_) {
            close();
            return Result<VideoStreamInfo>::fail(ErrorCode::InternalError,
                                                 "avformat_alloc_context failed");
        }
        fmt_ctx_->pb = avio_ctx_;
        fmt_ctx_->flags |= AVFMT_FLAG_CUSTOM_IO;

        const char* hint = hint_name.empty() ? nullptr : hint_name.c_str();
        const int err = avformat_open_input(&fmt_ctx_, hint, nullptr, nullptr);
        if (err < 0) {
            close();
            return Result<VideoStreamInfo>::fail(
                ErrorCode::FormatError, "avformat_open_input (stream) failed: " + av_err_string(err));
        }
        return init_streams();
    }

    void close() override {
        if (sws_ctx_) {
            sws_freeContext(sws_ctx_);
            sws_ctx_ = nullptr;
        }
        sws_w_ = 0;
        sws_h_ = 0;
        sws_src_fmt_ = AV_PIX_FMT_NONE;

        if (swr_ctx_) {
            swr_free(&swr_ctx_);
            swr_ctx_ = nullptr;
        }
        if (pending_frame_) av_frame_free(&pending_frame_);
        if (best_frame_) av_frame_free(&best_frame_);
        if (decode_frame_) av_frame_free(&decode_frame_);
        if (audio_frame_) av_frame_free(&audio_frame_);
        if (pkt_) av_packet_free(&pkt_);
        if (video_ctx_) avcodec_free_context(&video_ctx_);
        if (audio_ctx_) avcodec_free_context(&audio_ctx_);
        if (fmt_ctx_) avformat_close_input(&fmt_ctx_);
        if (avio_ctx_) {
            av_freep(&avio_ctx_->buffer);
            avio_context_free(&avio_ctx_);
        }
        stream_state_.reset();
        video_stream_idx_ = -1;
        audio_stream_idx_ = -1;
        has_pending_frame_ = false;
        pending_pts_sec_ = 0.0;
        demux_eof_ = false;
        video_eof_ = false;
        audio_eof_ = false;
        video_flushed_ = false;
        audio_flushed_ = false;
        next_frame_index_ = 0;
        last_decoded_pts_sec_ = -1.0;
        audio_queue_.clear();
        audio_resample_buf_.clear();
        info_ = {};
    }

    [[nodiscard]] bool is_open() const noexcept override {
        return fmt_ctx_ != nullptr && video_ctx_ != nullptr;
    }

    [[nodiscard]] const VideoStreamInfo& info() const noexcept override { return info_; }

    [[nodiscard]] Result<void> seek(double time_sec) override {
        if (!is_open()) {
            return Result<void>::fail(ErrorCode::InvalidArgument, "VideoDecoder not open");
        }
        if (time_sec < 0.0) time_sec = 0.0;
        const AVStream* vs = fmt_ctx_->streams[video_stream_idx_];
        int64_t ts = 0;
        if (vs && vs->time_base.num > 0 && vs->time_base.den > 0) {
            ts = av_rescale_q(static_cast<int64_t>(std::llround(time_sec * AV_TIME_BASE)),
                              AV_TIME_BASE_Q, vs->time_base);
        }
        int err = av_seek_frame(fmt_ctx_, video_stream_idx_, ts, AVSEEK_FLAG_BACKWARD);
        if (err < 0) {
            err = av_seek_frame(fmt_ctx_, -1,
                                static_cast<int64_t>(std::llround(time_sec * AV_TIME_BASE)),
                                AVSEEK_FLAG_BACKWARD);
        }
        if (err < 0) {
            return Result<void>::fail(ErrorCode::IoError,
                                      "av_seek_frame failed: " + av_err_string(err));
        }
        avcodec_flush_buffers(video_ctx_);
        if (audio_ctx_) avcodec_flush_buffers(audio_ctx_);
        av_frame_unref(pending_frame_);
        av_frame_unref(best_frame_);
        has_pending_frame_ = false;
        pending_pts_sec_ = 0.0;
        demux_eof_ = false;
        video_eof_ = false;
        audio_eof_ = false;
        video_flushed_ = false;
        audio_flushed_ = false;
        audio_queue_.clear();
        next_frame_index_ = (info_.fps > 0.0)
                                ? static_cast<int64_t>(std::llround(time_sec * info_.fps))
                                : 0;
        last_decoded_pts_sec_ = -1.0;
        return Result<void>::ok();
    }

    [[nodiscard]] bool decode_first_frame(std::vector<uint8_t>& out_rgba, uint32_t& out_w,
                                          uint32_t& out_h, int64_t& out_frame_index) override {
        double pts_sec = 0.0;
        bool eof = false;
        return step_one_frame(out_rgba, out_w, out_h, out_frame_index, pts_sec, eof);
    }

    [[nodiscard]] bool step_one_frame(std::vector<uint8_t>& out_rgba, uint32_t& out_w,
                                      uint32_t& out_h, int64_t& out_frame_index,
                                      double& out_pts_sec, bool& out_eof) override {
        out_eof = false;
        if (!is_open()) {
            out_eof = true;
            return false;
        }
        if (has_pending_frame_) {
            av_frame_unref(best_frame_);
            av_frame_move_ref(best_frame_, pending_frame_);
            has_pending_frame_ = false;
            out_pts_sec = pending_pts_sec_;
            last_decoded_pts_sec_ = out_pts_sec;
            out_frame_index = next_frame_index_++;
            return convert_frame_to_rgba(best_frame_, out_rgba, out_w, out_h);
        }
        while (!video_eof_) {
            double pts = 0.0;
            const int rc = receive_next_video_frame(decode_frame_, pts);
            if (rc > 0) {
                out_pts_sec = pts;
                last_decoded_pts_sec_ = pts;
                out_frame_index = next_frame_index_++;
                return convert_frame_to_rgba(decode_frame_, out_rgba, out_w, out_h);
            }
            if (rc == 0) {
                pump_one_packet();
                continue;
            }
            video_eof_ = true;
            break;
        }
        out_eof = true;
        return false;
    }

    [[nodiscard]] bool step_to_time(double target_time_sec, std::vector<uint8_t>& out_rgba,
                                    uint32_t& out_w, uint32_t& out_h, int64_t& out_frame_index,
                                    bool& out_eof) override {
        out_eof = false;
        if (!is_open()) {
            out_eof = true;
            return false;
        }
        const double frame_dur = (info_.fps > 0.0) ? (1.0 / info_.fps) : (1.0 / 30.0);
        const double eps = frame_dur * 0.5;
        bool got_best = false;
        double best_pts = 0.0;
        int64_t best_idx = 0;

        auto accept_frame = [&](AVFrame* f, double pts) {
            av_frame_unref(best_frame_);
            av_frame_move_ref(best_frame_, f);
            got_best = true;
            best_pts = pts;
            best_idx = next_frame_index_++;
            last_decoded_pts_sec_ = pts;
        };

        if (has_pending_frame_) {
            if (pending_pts_sec_ <= target_time_sec + eps) {
                has_pending_frame_ = false;
                accept_frame(pending_frame_, pending_pts_sec_);
            } else {
                // Keep audio topped up slightly even when holding a future video frame?
                // Audio packets are already decoded during pump_one_packet when searching.
                return false;
            }
        }

        while (!video_eof_) {
            double pts = 0.0;
            const int rc = receive_next_video_frame(decode_frame_, pts);
            if (rc > 0) {
                if (pts <= target_time_sec + eps) {
                    accept_frame(decode_frame_, pts);
                    continue;
                }
                av_frame_unref(pending_frame_);
                av_frame_move_ref(pending_frame_, decode_frame_);
                pending_pts_sec_ = pts;
                has_pending_frame_ = true;
                break;
            }
            if (rc == 0) {
                pump_one_packet();
                continue;
            }
            video_eof_ = true;
            break;
        }

        if (got_best) {
            out_frame_index = best_idx;
            (void)best_pts;
            return convert_frame_to_rgba(best_frame_, out_rgba, out_w, out_h);
        }
        if (video_eof_ && !has_pending_frame_) {
            out_eof = true;
        }
        return false;
    }

    [[nodiscard]] size_t pop_audio_f32(std::vector<float>& out_interleaved,
                                       size_t max_frames) override {
        out_interleaved.clear();
        if (!info_.has_audio || info_.audio_channels == 0u || max_frames == 0u) return 0u;

        // If audio queue is running low while the video is still open, read ahead gently if
        // no pending frame is blocking (never drop video frames).
        const size_t ch = static_cast<size_t>(info_.audio_channels);
        const size_t avail_frames = audio_queue_.size() / ch;
        const size_t frames = std::min(avail_frames, max_frames);
        if (frames == 0u) return 0u;
        const size_t samples = frames * ch;
        out_interleaved.resize(samples);
        for (size_t i = 0; i < samples; ++i) {
            out_interleaved[i] = audio_queue_.front();
            audio_queue_.pop_front();
        }
        return frames;
    }

    void clear_audio_queue() override { audio_queue_.clear(); }

private:
    Result<VideoStreamInfo> init_streams() {
        int err = avformat_find_stream_info(fmt_ctx_, nullptr);
        if (err < 0) {
            close();
            return Result<VideoStreamInfo>::fail(
                ErrorCode::FormatError, "avformat_find_stream_info failed: " + av_err_string(err));
        }

        const AVCodec* vdec = nullptr;
        video_stream_idx_ = av_find_best_stream(fmt_ctx_, AVMEDIA_TYPE_VIDEO, -1, -1, &vdec, 0);
        if (video_stream_idx_ < 0 || !vdec) {
            close();
            return Result<VideoStreamInfo>::fail(ErrorCode::FormatError,
                                                 "No decodable video stream found");
        }
        const AVStream* vs = fmt_ctx_->streams[video_stream_idx_];
        video_ctx_ = avcodec_alloc_context3(vdec);
        if (!video_ctx_) {
            close();
            return Result<VideoStreamInfo>::fail(ErrorCode::InternalError,
                                                 "avcodec_alloc_context3 (video) failed");
        }
        err = avcodec_parameters_to_context(video_ctx_, vs->codecpar);
        if (err < 0) {
            close();
            return Result<VideoStreamInfo>::fail(
                ErrorCode::FormatError,
                "avcodec_parameters_to_context (video) failed: " + av_err_string(err));
        }
        video_ctx_->thread_count = 0; // auto threads
        err = avcodec_open2(video_ctx_, vdec, nullptr);
        if (err < 0) {
            close();
            return Result<VideoStreamInfo>::fail(
                ErrorCode::FormatError, "avcodec_open2 (video) failed: " + av_err_string(err));
        }

        info_.width = video_ctx_->width > 0 ? static_cast<uint32_t>(video_ctx_->width) : 0u;
        info_.height = video_ctx_->height > 0 ? static_cast<uint32_t>(video_ctx_->height) : 0u;

        AVRational fr = av_guess_frame_rate(fmt_ctx_, const_cast<AVStream*>(vs), nullptr);
        if (fr.num <= 0 || fr.den <= 0) fr = vs->avg_frame_rate;
        if (fr.num <= 0 || fr.den <= 0) fr = vs->r_frame_rate;
        info_.fps = (fr.num > 0 && fr.den > 0) ? av_q2d(fr) : 30.0;
        if (!std::isfinite(info_.fps) || info_.fps <= 0.0) info_.fps = 30.0;

        if (vs->duration != AV_NOPTS_VALUE && vs->duration > 0 && vs->time_base.num > 0 &&
            vs->time_base.den > 0) {
            info_.duration_sec = static_cast<double>(vs->duration) * av_q2d(vs->time_base);
        } else if (fmt_ctx_->duration != AV_NOPTS_VALUE && fmt_ctx_->duration > 0) {
            info_.duration_sec = static_cast<double>(fmt_ctx_->duration) / AV_TIME_BASE;
        }
        if (vs->nb_frames > 0) {
            info_.frame_count = static_cast<uint64_t>(vs->nb_frames);
        } else if (info_.duration_sec > 0.0 && info_.fps > 0.0) {
            info_.frame_count = static_cast<uint64_t>(std::llround(info_.duration_sec * info_.fps));
        }

        // Optional audio stream.
        const AVCodec* adec = nullptr;
        audio_stream_idx_ = av_find_best_stream(fmt_ctx_, AVMEDIA_TYPE_AUDIO, -1, -1, &adec, 0);
        if (audio_stream_idx_ >= 0 && adec) {
            const AVStream* as = fmt_ctx_->streams[audio_stream_idx_];
            audio_ctx_ = avcodec_alloc_context3(adec);
            if (audio_ctx_ && avcodec_parameters_to_context(audio_ctx_, as->codecpar) >= 0 &&
                avcodec_open2(audio_ctx_, adec, nullptr) >= 0) {
                const int in_sr = audio_ctx_->sample_rate > 0 ? audio_ctx_->sample_rate : 48000;
#if LIBAVUTIL_VERSION_MAJOR >= 57
                const int in_ch = audio_ctx_->ch_layout.nb_channels > 0
                                      ? audio_ctx_->ch_layout.nb_channels
                                      : 2;
                const int out_ch = std::clamp(in_ch, 1, 2);
                AVChannelLayout in_layout{};
                if (audio_ctx_->ch_layout.nb_channels > 0) {
                    av_channel_layout_copy(&in_layout, &audio_ctx_->ch_layout);
                } else {
                    av_channel_layout_default(&in_layout, in_ch);
                }
                AVChannelLayout out_layout{};
                av_channel_layout_default(&out_layout, out_ch);
                int swr_err = swr_alloc_set_opts2(&swr_ctx_, &out_layout, AV_SAMPLE_FMT_FLT, in_sr,
                                                  &in_layout, audio_ctx_->sample_fmt, in_sr, 0,
                                                  nullptr);
                av_channel_layout_uninit(&in_layout);
                av_channel_layout_uninit(&out_layout);
                if (swr_err >= 0 && swr_ctx_ && swr_init(swr_ctx_) >= 0) {
                    info_.has_audio = true;
                    info_.audio_sample_rate = static_cast<uint32_t>(in_sr);
                    info_.audio_channels = static_cast<uint32_t>(out_ch);
                } else {
                    if (swr_ctx_) swr_free(&swr_ctx_);
                    avcodec_free_context(&audio_ctx_);
                    audio_stream_idx_ = -1;
                }
#else
                const int in_ch = audio_ctx_->channels > 0 ? audio_ctx_->channels : 2;
                const int out_ch = std::clamp(in_ch, 1, 2);
                const int64_t in_layout = audio_ctx_->channel_layout != 0
                                              ? static_cast<int64_t>(audio_ctx_->channel_layout)
                                              : av_get_default_channel_layout(in_ch);
                const int64_t out_layout = av_get_default_channel_layout(out_ch);
                swr_ctx_ = swr_alloc_set_opts(nullptr, out_layout, AV_SAMPLE_FMT_FLT, in_sr,
                                              in_layout, audio_ctx_->sample_fmt, in_sr, 0,
                                              nullptr);
                if (swr_ctx_ && swr_init(swr_ctx_) >= 0) {
                    info_.has_audio = true;
                    info_.audio_sample_rate = static_cast<uint32_t>(in_sr);
                    info_.audio_channels = static_cast<uint32_t>(out_ch);
                } else {
                    if (swr_ctx_) swr_free(&swr_ctx_);
                    avcodec_free_context(&audio_ctx_);
                    audio_stream_idx_ = -1;
                }
#endif
            } else {
                if (audio_ctx_) avcodec_free_context(&audio_ctx_);
                audio_stream_idx_ = -1;
            }
        }

        pkt_ = av_packet_alloc();
        decode_frame_ = av_frame_alloc();
        best_frame_ = av_frame_alloc();
        pending_frame_ = av_frame_alloc();
        audio_frame_ = av_frame_alloc();
        if (!pkt_ || !decode_frame_ || !best_frame_ || !pending_frame_ || !audio_frame_) {
            close();
            return Result<VideoStreamInfo>::fail(ErrorCode::InternalError,
                                                 "Failed allocating FFmpeg frame/packet buffers");
        }
        return Result<VideoStreamInfo>::ok(info_);
    }

    int receive_next_video_frame(AVFrame* out_frame, double& out_pts_sec) {
        if (!video_ctx_) return -1;
        const int rc = avcodec_receive_frame(video_ctx_, out_frame);
        if (rc == 0) {
            const AVStream* vs = fmt_ctx_->streams[video_stream_idx_];
            int64_t pts = out_frame->best_effort_timestamp;
            if (pts == AV_NOPTS_VALUE) pts = out_frame->pts;
            if (pts != AV_NOPTS_VALUE && vs && vs->time_base.num > 0 && vs->time_base.den > 0) {
                int64_t start = (vs->start_time != AV_NOPTS_VALUE) ? vs->start_time : 0;
                out_pts_sec = static_cast<double>(pts - start) * av_q2d(vs->time_base);
                if (out_pts_sec < 0.0) out_pts_sec = 0.0;
            } else if (info_.fps > 0.0) {
                out_pts_sec = static_cast<double>(next_frame_index_) / info_.fps;
            } else {
                out_pts_sec = (last_decoded_pts_sec_ >= 0.0) ? last_decoded_pts_sec_ + 1.0 / 30.0
                                                             : 0.0;
            }
            return 1;
        }
        if (rc == AVERROR(EAGAIN)) return 0;
        return -1; // EOF or fatal error
    }

    void drain_audio_decoder() {
        if (!audio_ctx_ || !swr_ctx_ || audio_eof_) return;
        const size_t max_queue_samples =
            static_cast<size_t>(std::max<uint32_t>(1u, info_.audio_sample_rate)) *
            static_cast<size_t>(std::max<uint32_t>(1u, info_.audio_channels)) * 2u;
        while (true) {
            const int rc = avcodec_receive_frame(audio_ctx_, audio_frame_);
            if (rc == AVERROR(EAGAIN)) break;
            if (rc == AVERROR_EOF || rc < 0) {
                audio_eof_ = true;
                break;
            }
            const int out_samples =
                swr_get_out_samples(swr_ctx_, audio_frame_->nb_samples);
            if (out_samples > 0 && info_.audio_channels > 0u) {
                const size_t needed =
                    static_cast<size_t>(out_samples) * static_cast<size_t>(info_.audio_channels);
                audio_resample_buf_.resize(needed);
                uint8_t* dst[1] = {reinterpret_cast<uint8_t*>(audio_resample_buf_.data())};
                const int converted =
                    swr_convert(swr_ctx_, dst, out_samples,
                                const_cast<const uint8_t**>(audio_frame_->extended_data),
                                audio_frame_->nb_samples);
                if (converted > 0) {
                    const size_t total = static_cast<size_t>(converted) *
                                         static_cast<size_t>(info_.audio_channels);
                    if (audio_queue_.size() < max_queue_samples) {
                        const size_t room = max_queue_samples - audio_queue_.size();
                        const size_t to_push = std::min(total, room);
                        for (size_t i = 0; i < to_push; ++i) {
                            audio_queue_.push_back(audio_resample_buf_[i]);
                        }
                    }
                }
            }
            av_frame_unref(audio_frame_);
        }
    }

    void pump_one_packet() {
        if (demux_eof_) {
            if (!video_flushed_ && video_ctx_) {
                (void)avcodec_send_packet(video_ctx_, nullptr);
                video_flushed_ = true;
            }
            if (!audio_flushed_ && audio_ctx_) {
                (void)avcodec_send_packet(audio_ctx_, nullptr);
                audio_flushed_ = true;
            }
            drain_audio_decoder();
            return;
        }
        const int rc = av_read_frame(fmt_ctx_, pkt_);
        if (rc < 0) {
            demux_eof_ = true;
            if (!video_flushed_ && video_ctx_) {
                (void)avcodec_send_packet(video_ctx_, nullptr);
                video_flushed_ = true;
            }
            if (!audio_flushed_ && audio_ctx_) {
                (void)avcodec_send_packet(audio_ctx_, nullptr);
                audio_flushed_ = true;
            }
            drain_audio_decoder();
            return;
        }
        if (pkt_->stream_index == video_stream_idx_) {
            (void)avcodec_send_packet(video_ctx_, pkt_);
        } else if (audio_ctx_ && pkt_->stream_index == audio_stream_idx_) {
            (void)avcodec_send_packet(audio_ctx_, pkt_);
            drain_audio_decoder();
        }
        av_packet_unref(pkt_);
    }

    bool convert_frame_to_rgba(const AVFrame* frame, std::vector<uint8_t>& out_rgba,
                               uint32_t& out_w, uint32_t& out_h) {
        if (!frame || frame->width <= 0 || frame->height <= 0) return false;
        const int w = frame->width;
        const int h = frame->height;
        bool full_range = false;
        const AVPixelFormat src_fmt =
            normalize_pix_fmt(static_cast<AVPixelFormat>(frame->format), full_range);
        if (src_fmt == AV_PIX_FMT_NONE) return false;

        if (!sws_ctx_ || sws_w_ != w || sws_h_ != h || sws_src_fmt_ != src_fmt ||
            sws_src_full_ != full_range) {
            sws_ctx_ = sws_getCachedContext(sws_ctx_, w, h, src_fmt, w, h, AV_PIX_FMT_RGBA,
                                            SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!sws_ctx_) return false;
            if (full_range) {
                int* inv_table = nullptr;
                int* table = nullptr;
                int src_r = 0, dst_r = 0, br = 0, con = 0, sat = 0;
                if (sws_getColorspaceDetails(sws_ctx_, &inv_table, &src_r, &table, &dst_r, &br,
                                             &con, &sat) >= 0) {
                    (void)sws_setColorspaceDetails(sws_ctx_, inv_table, 1, table, dst_r, br, con,
                                                   sat);
                }
            }
            sws_w_ = w;
            sws_h_ = h;
            sws_src_fmt_ = src_fmt;
            sws_src_full_ = full_range;
        }
        const size_t stride = static_cast<size_t>(w) * 4u;
        out_rgba.resize(stride * static_cast<size_t>(h));
        uint8_t* dst_data[4] = {out_rgba.data(), nullptr, nullptr, nullptr};
        int dst_linesize[4] = {static_cast<int>(stride), 0, 0, 0};
        const int scaled = sws_scale(sws_ctx_, frame->data, frame->linesize, 0, h, dst_data,
                                     dst_linesize);
        if (scaled <= 0) return false;
        out_w = static_cast<uint32_t>(w);
        out_h = static_cast<uint32_t>(h);
        info_.width = out_w;
        info_.height = out_h;
        return true;
    }

    std::unique_ptr<AvioStreamState> stream_state_;
    AVIOContext* avio_ctx_ = nullptr;
    AVFormatContext* fmt_ctx_ = nullptr;
    AVCodecContext* video_ctx_ = nullptr;
    AVCodecContext* audio_ctx_ = nullptr;
    SwsContext* sws_ctx_ = nullptr;
    SwrContext* swr_ctx_ = nullptr;
    AVPacket* pkt_ = nullptr;
    AVFrame* decode_frame_ = nullptr;
    AVFrame* best_frame_ = nullptr;
    AVFrame* pending_frame_ = nullptr;
    AVFrame* audio_frame_ = nullptr;
    int video_stream_idx_ = -1;
    int audio_stream_idx_ = -1;
    int sws_w_ = 0;
    int sws_h_ = 0;
    AVPixelFormat sws_src_fmt_ = AV_PIX_FMT_NONE;
    bool sws_src_full_ = false;
    bool has_pending_frame_ = false;
    double pending_pts_sec_ = 0.0;
    bool demux_eof_ = false;
    bool video_eof_ = false;
    bool audio_eof_ = false;
    bool video_flushed_ = false;
    bool audio_flushed_ = false;
    int64_t next_frame_index_ = 0;
    double last_decoded_pts_sec_ = -1.0;
    std::deque<float> audio_queue_;
    std::vector<float> audio_resample_buf_;
    VideoStreamInfo info_{};
};

} // namespace

bool VideoDecoder::is_available() noexcept { return true; }

std::unique_ptr<VideoDecoder> VideoDecoder::create() {
    return std::make_unique<FfmpegVideoDecoder>();
}

} // namespace proscenia
