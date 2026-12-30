#include "proscenia/engine/unity_object_bridge.hpp"

#include "bridge_internal.hpp"

#include "proscenia/assets/asset_bundle.hpp"
#include "proscenia/assets/binary_reader.hpp"
#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/audio/audio_backend.hpp"
#include "proscenia/core/log.hpp"
#include "proscenia/video/video_decoder.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include "proscenia/core/memory.hpp"

namespace proscenia {

using namespace bridge_detail;

struct UnityObjectBridge::VideoPlayerRuntime {
    std::unique_ptr<VideoDecoder> decoder;
    uint64_t audio_voice_id = 0;
    uint32_t audio_sr = 0;
    uint32_t audio_ch = 0;
    std::vector<uint8_t> rgba_scratch;
    std::vector<float> pcm_scratch;
    bool eof_fired = false;
};

namespace {

bool is_vp_go_active(const NativeAssetObject* go) noexcept {
    const NativeAssetObject* cur = go;
    int guard = 0;
    while (cur && guard++ < 128) {
        if (!cur->active_self) return false;
        const auto* tr = cur->transform;
        if (!tr || !tr->parent) break;
        cur = tr->parent->owner_go;
    }
    return true;
}

std::string resolve_video_url_path(const UnityObjectBridge& bridge, std::string_view raw_url) {
    if (raw_url.empty()) return {};
    std::string cleaned;
    if (auto dec = uwr_decode_url_path(raw_url); dec && !dec->empty()) {
        cleaned = *dec;
    } else {
        cleaned.assign(raw_url);
    }
    std::error_code ec;
    if (std::filesystem::is_regular_file(cleaned, ec)) {
        return cleaned;
    }
    if (!bridge.streaming_assets_path_utf8().empty()) {
        const auto p = std::filesystem::path(bridge.streaming_assets_path_utf8()) / cleaned;
        if (std::filesystem::is_regular_file(p, ec)) return p.string();
    }
    if (!bridge.data_path_utf8().empty()) {
        const auto p = std::filesystem::path(bridge.data_path_utf8()) / cleaned;
        if (std::filesystem::is_regular_file(p, ec)) return p.string();
    }
    return {};
}

} // namespace

UnityObjectBridge::UnityObjectBridge() = default;

UnityObjectBridge::~UnityObjectBridge() {
    for (auto& [vp, rt] : video_players_) {
        (void)vp;
        if (rt && rt->audio_voice_id != 0u && audio_backend_) {
            audio_backend_->stop_voice(rt->audio_voice_id);
        }
    }
    video_players_.clear();
    clear_immediate_gfx_state(this);
    clear_2d_core_state(this);
    clear_2d_vfx_state(this);
    temp_rt_pool_.clear();
    objects_.clear();
    by_ptr_.clear();
    by_resource_key_.clear();
    by_asset_key_.clear();
    assemblies_.clear();
    classes_.clear();
}

NativeAssetObject* UnityObjectBridge::get_video_player_output_texture(
    const NativeAssetObject* vp) const noexcept {
    if (!vp) return nullptr;
    if (vp->vp_target_texture && is_object_alive(vp->vp_target_texture)) {
        return vp->vp_target_texture;
    }
    if (vp->vp_internal_texture && is_object_alive(vp->vp_internal_texture)) {
        return vp->vp_internal_texture;
    }
    return nullptr;
}

NativeAssetObject* UnityObjectBridge::ensure_video_player_internal_texture(
    proscenia_script_host_t* host, NativeAssetObject* vp) {
    if (!vp) return nullptr;
    if (vp->vp_internal_texture && is_object_alive(vp->vp_internal_texture)) {
        return vp->vp_internal_texture;
    }
    auto obj = std::make_unique<NativeAssetObject>();
    obj->instance_id = next_instance_id_++;
    obj->class_id = 28; // Texture2D
    obj->name_utf8 = vp->name_utf8.empty() ? "VideoPlayerTexture" : (vp->name_utf8 + "_VideoTex");
    obj->name_utf16 = utf8_to_utf16_basic(obj->name_utf8);
    obj->rt_width = static_cast<int32_t>(vp->vp_width);
    obj->rt_height = static_cast<int32_t>(vp->vp_height);
    obj->runtime_rgba_bottom_up = false;
    NativeAssetObject* raw = obj.get();
    by_ptr_.emplace(raw, raw);
    if (host && host->vtable && host->vtable->create_object && cls_texture2d_ != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_vm_object_t managed = PROSCENIA_VM_HANDLE_NULL;
        char eb[128] = {};
        proscenia_error_buf_t e{eb, sizeof(eb)};
        if (host->vtable->create_object(host, cls_texture2d_, &managed, &e) == PROSCENIA_SCRIPT_OK &&
            managed != PROSCENIA_VM_HANDLE_NULL) {
            if (host->vtable->set_field_ptr) {
                (void)host->vtable->set_field_ptr(host, managed, "m_CachedPtr", raw);
            }
            if (host->vtable->retain_handle) {
                proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->retain_handle(host, managed, 0, &gh) == PROSCENIA_SCRIPT_OK) {
                    raw->gc_handle = gh;
                }
            }
        }
    }
    objects_.push_back(std::move(obj));
    vp->vp_internal_texture = raw;
    return raw;
}

void UnityObjectBridge::release_video_player_runtime(NativeAssetObject* vp) {
    if (!vp) return;
    auto it = video_players_.find(vp);
    if (it != video_players_.end()) {
        if (it->second && it->second->audio_voice_id != 0u && audio_backend_) {
            audio_backend_->stop_voice(it->second->audio_voice_id);
        }
        video_players_.erase(it);
    }
    vp->vp_has_real_decoder = false;
}

bool UnityObjectBridge::prepare_video_player(proscenia_script_host_t* host,
                                             NativeAssetObject* vp) {
    if (!vp) return false;
    release_video_player_runtime(vp);
    vp->vp_prepared = false;
    vp->vp_frame = -1;
    vp->vp_time = 0.0;

    auto apply_frame_to_target = [&](uint32_t w, uint32_t h, const std::vector<uint8_t>& rgba) {
        if (w == 0u || h == 0u || rgba.size() < static_cast<size_t>(w) * static_cast<size_t>(h) * 4u) {
            return;
        }
        NativeAssetObject* dst = (vp->vp_target_texture && is_object_alive(vp->vp_target_texture))
                                     ? vp->vp_target_texture
                                     : ensure_video_player_internal_texture(host, vp);
        if (!dst) return;
        dst->rt_width = static_cast<int32_t>(w);
        dst->rt_height = static_cast<int32_t>(h);
        dst->runtime_rgba = rgba;
        dst->runtime_rgba_bottom_up = false;
        dst->runtime_rgb24 = false;
        ++dst->runtime_tex_gen;
        if (vp->vp_render_mode == 3 && vp->vp_target_material_renderer &&
            is_object_alive(vp->vp_target_material_renderer)) {
            if (auto* mat = const_cast<NativeAssetObject*>(
                    get_renderer_material(vp->vp_target_material_renderer))) {
                const std::string& prop = vp->vp_target_material_property.empty()
                                              ? std::string("_MainTex")
                                              : vp->vp_target_material_property;
                const int32_t prop_id = intern_shader_prop_id(prop);
                auto& slots = material_textures_[mat];
                bool updated = false;
                for (auto& [pid, ptex] : slots) {
                    if (pid == prop_id) {
                        ptex = dst;
                        updated = true;
                        break;
                    }
                }
                if (!updated) slots.emplace_back(prop_id, dst);
                if (texture_bound_cb_) {
                    texture_bound_cb_(*mat, prop_id, *dst);
                }
            }
        }
    };

    if (VideoDecoder::is_available()) {
        auto decoder = VideoDecoder::create();
        Result<VideoStreamInfo> open_r =
            Result<VideoStreamInfo>::fail(ErrorCode::NotFound, "No video source");
        std::string source_label;
        const bool prefer_url = (vp->vp_data_source == 1 || !vp->vp_clip) && !vp->vp_url.empty();
        if (prefer_url) {
            const std::string resolved = resolve_video_url_path(*this, vp->vp_url);
            if (!resolved.empty()) {
                source_label = resolved;
                open_r = decoder->open_file(resolved);
            }
        } else if (vp->vp_clip && is_object_alive(vp->vp_clip)) {
            const auto* clip = vp->vp_clip;
            if (assets_ && !clip->vc_resource_source.empty()) {
                auto sr_r = assets_->open_stream_reader(clip->vc_resource_source,
                                                        clip->vc_resource_offset,
                                                        clip->vc_resource_size);
                if (sr_r && sr_r.value()) {
                    std::shared_ptr<StreamReader> shared_sr(std::move(sr_r.value()));
                    VideoByteSource src{};
                    src.total_size = shared_sr->size();
                    src.read_at = [shared_sr](uint64_t off, uint8_t* dst, size_t len) -> size_t {
                        return shared_sr->read_at(off, dst, len);
                    };
                    source_label = clip->name_utf8.empty() ? clip->vc_resource_source : clip->name_utf8;
                    std::string hint = clip->vc_original_path.empty() ? clip->vc_resource_source
                                                                      : clip->vc_original_path;
                    open_r = decoder->open_stream(std::move(src), hint);
                }
            }
            if (!open_r && !clip->vc_original_path.empty()) {
                std::error_code ec;
                if (std::filesystem::is_regular_file(clip->vc_original_path, ec)) {
                    source_label = clip->vc_original_path;
                    open_r = decoder->open_file(clip->vc_original_path);
                }
            }
        }

        if (open_r) {
            const auto& info = open_r.value();
            auto rt = std::make_unique<VideoPlayerRuntime>();
            rt->decoder = std::move(decoder);
            vp->vp_width = info.width;
            vp->vp_height = info.height;
            vp->vp_frame_rate = static_cast<float>(info.fps);
            vp->vp_length = info.duration_sec;
            vp->vp_frame_count = info.frame_count;
            vp->vp_audio_track_count = info.has_audio ? 1u : 0u;
            vp->vp_has_real_decoder = true;
            uint32_t fw = 0, fh = 0;
            int64_t fidx = 0;
            if (rt->decoder->decode_first_frame(rt->rgba_scratch, fw, fh, fidx)) {
                vp->vp_frame = fidx;
                apply_frame_to_target(fw, fh, rt->rgba_scratch);
                if (vp->vp_send_frame_ready_events) {
                    pending_video_events_.push_back(
                        {vp, VideoEventKind::FrameReady, vp->vp_generation, 0, fidx});
                }
            }
            video_players_[vp] = std::move(rt);
            vp->vp_prepared = true;
            pending_video_events_.push_back(
                {vp, VideoEventKind::PrepareCompleted, vp->vp_generation, 0, -1});
            log_message(LogLevel::Info, "[VIDEO] Prepared \"" + source_label + "\" (" +
                                            std::to_string(info.width) + "x" +
                                            std::to_string(info.height) + ", " +
                                            std::to_string(info.fps) + " fps, audio=" +
                                            (info.has_audio ? "yes" : "no") + ")");
            return true;
        }
        log_message(LogLevel::Warning,
                    "[VIDEO] Failed to open video \"" +
                        (source_label.empty() ? vp->name_utf8 : source_label) + "\": " +
                        open_r.error().message + " (using auto-complete fallback)");
    }

    // Graceful fallback when FFmpeg is disabled/absent or source failed to open.
    vp->vp_has_real_decoder = false;
    vp->vp_prepared = true;
    pending_video_events_.push_back(
        {vp, VideoEventKind::PrepareCompleted, vp->vp_generation, 0, -1});
    return false;
}

void UnityObjectBridge::play_video_player(proscenia_script_host_t* host, NativeAssetObject* vp) {
    if (!vp) return;
    if ((vp->vp_paused || vp->vp_prepared) && vp->vp_has_real_decoder &&
        video_players_.contains(vp)) {
        vp->vp_paused = false;
        vp->vp_playing = true;
        ++vp->vp_generation;
        pending_video_events_.push_back(
            {vp, VideoEventKind::Started, vp->vp_generation, 0, vp->vp_frame});
        return;
    }
    if (vp->vp_prepared && !vp->vp_has_real_decoder) {
        vp->vp_playing = true;
        vp->vp_paused = false;
        vp->vp_time = 0.0;
        ++vp->vp_generation;
        pending_video_events_.push_back(
            {vp, VideoEventKind::Started, vp->vp_generation, 1, vp->vp_frame});
        return;
    }
    ++vp->vp_generation;
    const bool had_real = prepare_video_player(host, vp);
    vp->vp_playing = true;
    vp->vp_paused = false;
    vp->vp_time = 0.0;
    pending_video_events_.push_back(
        {vp, VideoEventKind::Started, vp->vp_generation, had_real ? 0 : 1, vp->vp_frame});
    if (!had_real) {
        log_message(LogLevel::Info, "[VIDEO] Play \"" + vp->name_utf8 +
                                        "\" (no decoder backend; auto-completing)");
    }
}

void UnityObjectBridge::pause_video_player(NativeAssetObject* vp) {
    if (!vp) return;
    vp->vp_playing = false;
    vp->vp_paused = true;
    ++vp->vp_generation;
    if (auto it = video_players_.find(vp);
        it != video_players_.end() && it->second && it->second->audio_voice_id != 0u &&
        audio_backend_) {
        audio_backend_->set_voice_gain(it->second->audio_voice_id, 0.0f);
    }
}

void UnityObjectBridge::stop_video_player(NativeAssetObject* vp) {
    if (!vp) return;
    vp->vp_playing = false;
    vp->vp_paused = false;
    vp->vp_time = 0.0;
    vp->vp_frame = -1;
    ++vp->vp_generation;
    if (auto it = video_players_.find(vp); it != video_players_.end() && it->second) {
        if (it->second->audio_voice_id != 0u && audio_backend_) {
            audio_backend_->stop_voice(it->second->audio_voice_id);
            it->second->audio_voice_id = 0u;
        }
        if (it->second->decoder) {
            (void)it->second->decoder->seek(0.0);
        }
    }
}

void UnityObjectBridge::seek_video_player(proscenia_script_host_t* host, NativeAssetObject* vp,
                                          double time_sec) {
    if (!vp) return;
    if (time_sec < 0.0) time_sec = 0.0;
    if (vp->vp_length > 0.0 && time_sec > vp->vp_length) time_sec = vp->vp_length;
    vp->vp_time = time_sec;
    auto it = video_players_.find(vp);
    if (it == video_players_.end() || !it->second || !it->second->decoder) return;
    auto& rt = *it->second;
    if (rt.decoder->seek(time_sec)) {
        if (rt.audio_voice_id != 0u && audio_backend_) {
            audio_backend_->stop_voice(rt.audio_voice_id);
            rt.audio_voice_id = 0u;
        }
        uint32_t fw = 0, fh = 0;
        int64_t fidx = 0;
        bool eof = false;
        if (rt.decoder->step_to_time(time_sec, rt.rgba_scratch, fw, fh, fidx, eof)) {
            vp->vp_frame = fidx;
            NativeAssetObject* dst = (vp->vp_target_texture && is_object_alive(vp->vp_target_texture))
                                         ? vp->vp_target_texture
                                         : ensure_video_player_internal_texture(host, vp);
            if (dst) {
                dst->rt_width = static_cast<int32_t>(fw);
                dst->rt_height = static_cast<int32_t>(fh);
                dst->runtime_rgba = rt.rgba_scratch;
                dst->runtime_rgba_bottom_up = false;
                dst->runtime_rgb24 = false;
                ++dst->runtime_tex_gen;
            }
        }
    }
}

void UnityObjectBridge::step_video_player_forward(proscenia_script_host_t* host,
                                                  NativeAssetObject* vp) {
    if (!vp) return;
    auto it = video_players_.find(vp);
    if (it == video_players_.end() || !it->second || !it->second->decoder) return;
    auto& rt = *it->second;
    uint32_t fw = 0, fh = 0;
    int64_t fidx = 0;
    double pts = 0.0;
    bool eof = false;
    if (rt.decoder->step_one_frame(rt.rgba_scratch, fw, fh, fidx, pts, eof)) {
        vp->vp_frame = fidx;
        vp->vp_time = pts;
        NativeAssetObject* dst = (vp->vp_target_texture && is_object_alive(vp->vp_target_texture))
                                     ? vp->vp_target_texture
                                     : ensure_video_player_internal_texture(host, vp);
        if (dst) {
            dst->rt_width = static_cast<int32_t>(fw);
            dst->rt_height = static_cast<int32_t>(fh);
            dst->runtime_rgba = rt.rgba_scratch;
            dst->runtime_rgba_bottom_up = false;
            dst->runtime_rgb24 = false;
            ++dst->runtime_tex_gen;
            if (vp->vp_render_mode == 3 && vp->vp_target_material_renderer &&
                is_object_alive(vp->vp_target_material_renderer)) {
                if (auto* mat = const_cast<NativeAssetObject*>(
                        get_renderer_material(vp->vp_target_material_renderer))) {
                    const std::string& prop = vp->vp_target_material_property.empty()
                                                  ? std::string("_MainTex")
                                                  : vp->vp_target_material_property;
                    const int32_t prop_id = intern_shader_prop_id(prop);
                    auto& slots = material_textures_[mat];
                    bool updated = false;
                    for (auto& [pid, ptex] : slots) {
                        if (pid == prop_id) {
                            ptex = dst;
                            updated = true;
                            break;
                        }
                    }
                    if (!updated) slots.emplace_back(prop_id, dst);
                    if (texture_bound_cb_) {
                        texture_bound_cb_(*mat, prop_id, *dst);
                    }
                }
            }
        }
        if (vp->vp_send_frame_ready_events) {
            pending_video_events_.push_back(
                {vp, VideoEventKind::FrameReady, vp->vp_generation, 0, fidx});
        }
    } else if (eof) {
        pending_video_events_.push_back(
            {vp, VideoEventKind::LoopPointReached, vp->vp_generation, 0, vp->vp_frame});
    }
}

void UnityObjectBridge::tick_video_players(proscenia_script_host_t* host, float dt_seconds) {
    if (dt_seconds < 0.0f) dt_seconds = 0.0f;
    // Trigger playOnAwake once per active VideoPlayer.
    std::vector<NativeAssetObject*> to_autoplay;
    for (const auto& up : objects_) {
        auto* vp = up.get();
        if (!vp || vp->class_id != 328 || vp->destroyed) continue;
        if (vp->vp_play_on_awake && !vp->vp_awoke_auto_play && vp->enabled &&
            is_vp_go_active(vp->owner_go) && (vp->vp_clip || !vp->vp_url.empty())) {
            vp->vp_awoke_auto_play = true;
            to_autoplay.push_back(vp);
        }
    }
    for (auto* vp : to_autoplay) {
        if (!vp->vp_playing && !vp->vp_paused) {
            play_video_player(host, vp);
        }
    }

    if (video_players_.empty()) return;
    std::vector<NativeAssetObject*> vps;
    vps.reserve(video_players_.size());
    for (const auto& [vp, rt] : video_players_) {
        (void)rt;
        if (vp) vps.push_back(vp);
    }
    for (auto* vp : vps) {
        if (!is_object_alive(vp)) continue;
        auto it = video_players_.find(vp);
        if (it == video_players_.end() || !it->second || !it->second->decoder) continue;
        auto& rt = *it->second;
        if (!vp->vp_playing || !vp->vp_has_real_decoder) continue;
        if (!vp->enabled || (vp->owner_go && !is_vp_go_active(vp->owner_go))) {
            if (rt.audio_voice_id != 0u && audio_backend_) {
                audio_backend_->set_voice_gain(rt.audio_voice_id, 0.0f);
            }
            continue;
        }
        const double speed = static_cast<double>(std::max(0.0f, vp->vp_playback_speed));
        vp->vp_time += static_cast<double>(dt_seconds) * speed;

        uint32_t fw = 0, fh = 0;
        int64_t fidx = 0;
        bool eof = false;
        const bool got_frame =
            rt.decoder->step_to_time(vp->vp_time, rt.rgba_scratch, fw, fh, fidx, eof);
        if (got_frame) {
            vp->vp_frame = fidx;
            NativeAssetObject* dst = (vp->vp_target_texture && is_object_alive(vp->vp_target_texture))
                                         ? vp->vp_target_texture
                                         : ensure_video_player_internal_texture(host, vp);
            if (dst) {
                dst->rt_width = static_cast<int32_t>(fw);
                dst->rt_height = static_cast<int32_t>(fh);
                dst->runtime_rgba = rt.rgba_scratch;
                dst->runtime_rgba_bottom_up = false;
                dst->runtime_rgb24 = false;
                ++dst->runtime_tex_gen;
                if (vp->vp_render_mode == 3 && vp->vp_target_material_renderer &&
                    is_object_alive(vp->vp_target_material_renderer)) {
                    if (auto* mat = const_cast<NativeAssetObject*>(
                            get_renderer_material(vp->vp_target_material_renderer))) {
                        const std::string& prop = vp->vp_target_material_property.empty()
                                                      ? std::string("_MainTex")
                                                      : vp->vp_target_material_property;
                        const int32_t prop_id = intern_shader_prop_id(prop);
                        auto& slots = material_textures_[mat];
                        bool updated = false;
                        for (auto& [pid, ptex] : slots) {
                            if (pid == prop_id) {
                                ptex = dst;
                                updated = true;
                                break;
                            }
                        }
                        if (!updated) slots.emplace_back(prop_id, dst);
                        if (texture_bound_cb_) {
                            texture_bound_cb_(*mat, prop_id, *dst);
                        }
                    }
                }
            }
            if (vp->vp_send_frame_ready_events) {
                pending_video_events_.push_back(
                    {vp, VideoEventKind::FrameReady, vp->vp_generation, 0, fidx});
            }
        }

        // Stream resampled audio PCM when enabled.
        const auto& info = rt.decoder->info();
        if (audio_backend_ && info.has_audio && vp->vp_audio_output_mode != 0 &&
            vp->vp_audio_track_enabled) {
            float gain = 0.0f;
            if (!audio_listener_pause_) {
                if (vp->vp_audio_output_mode == 1 && vp->vp_target_audio_source &&
                    is_object_alive(vp->vp_target_audio_source)) {
                    gain = compute_audio_source_effective_volume(vp->vp_target_audio_source);
                } else {
                    gain = vp->vp_direct_mute
                               ? 0.0f
                               : std::clamp(vp->vp_direct_volume * audio_listener_volume_, 0.0f,
                                            1.0f);
                }
            }
            if (rt.audio_voice_id == 0u) {
                auto vr = audio_backend_->create_pcm_stream(info.audio_sample_rate,
                                                            info.audio_channels, gain);
                if (vr && vr.value() != 0u) {
                    rt.audio_voice_id = vr.value();
                    rt.audio_sr = info.audio_sample_rate;
                    rt.audio_ch = info.audio_channels;
                }
            }
            if (rt.audio_voice_id != 0u) {
                audio_backend_->set_voice_gain(rt.audio_voice_id, gain);
                for (int k = 0; k < 4; ++k) {
                    const uint32_t free_f = audio_backend_->stream_free_frames(rt.audio_voice_id);
                    if (free_f < 1024u) break;
                    const size_t popped = rt.decoder->pop_audio_f32(rt.pcm_scratch, free_f);
                    if (popped == 0u) break;
                    audio_backend_->push_pcm_stream_f32(rt.audio_voice_id, rt.pcm_scratch);
                }
            }
        } else {
            rt.decoder->clear_audio_queue();
        }

        if (eof) {
            pending_video_events_.push_back(
                {vp, VideoEventKind::LoopPointReached, vp->vp_generation, 0, vp->vp_frame});
            if (vp->vp_loop) {
                (void)rt.decoder->seek(0.0);
                vp->vp_time = 0.0;
                vp->vp_frame = 0;
            } else {
                vp->vp_playing = false;
                if (rt.audio_voice_id != 0u && audio_backend_) {
                    audio_backend_->stop_voice(rt.audio_voice_id);
                    rt.audio_voice_id = 0u;
                }
            }
        }
    }
}

const NativeAssetObject* UnityObjectBridge::find_native(const void* cached_ptr) const noexcept {
    if (!cached_ptr) return nullptr;
    auto it = by_ptr_.find(cached_ptr);
    return it != by_ptr_.end() ? it->second : nullptr;
}

NativeAssetObject* UnityObjectBridge::find_native_mut(const void* cached_ptr) noexcept {
    if (!cached_ptr) return nullptr;
    auto it = by_ptr_.find(cached_ptr);
    return it != by_ptr_.end() ? it->second : nullptr;
}

bool UnityObjectBridge::is_object_alive(const NativeAssetObject* obj) const noexcept {
    if (!obj) return false;
    return find_native(obj) == obj && !obj->destroyed;
}

bool UnityObjectBridge::has_active_input_system_ui_module() const noexcept {
    if (!nis_state_.has_device_cb) return false;
    for (const auto& up : objects_) {
        const auto* obj = up.get();
        if (!obj || obj->destroyed || !obj->enabled || obj->class_id != 114) continue;
        if (obj->script_full_name == "UnityEngine.InputSystem.UI.InputSystemUIInputModule" &&
            is_go_hierarchy_active(obj->owner_go)) {
            return true;
        }
    }
    return false;
}

const NativeAssetObject* UnityObjectBridge::find_go_by_name(std::string_view name) const noexcept {
    for (const auto& up : objects_) {
        if (up && up->class_id == 1 && up->name_utf8 == name) {
            return up.get();
        }
    }
    return nullptr;
}

void UnityObjectBridge::release_all(proscenia_script_host_t* host) {
    if (host && host->vtable && host->vtable->release_handle) {
        for (auto& co : coroutines_) {
            release_coroutine_handles(host, co);
        }
        for (auto& op : pending_async_ops_) {
            if (op.op_gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                host->vtable->release_handle(host, op.op_gc_handle);
            }
        }
        for (auto& op : pending_scene_loads_) {
            if (op.op_gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                host->vtable->release_handle(host, op.op_gc_handle);
            }
        }
        for (auto& plc : player_loop_callbacks_) {
            if (plc.delegate_gc != PROSCENIA_VM_HANDLE_NULL) {
                host->vtable->release_handle(host, plc.delegate_gc);
            }
        }
        if (current_player_loop_gc_ != PROSCENIA_VM_HANDLE_NULL) {
            host->vtable->release_handle(host, current_player_loop_gc_);
            current_player_loop_gc_ = PROSCENIA_VM_HANDLE_NULL;
        }
        for (auto& [rn, vec] : ab_request_assets_) {
            (void)rn;
            for (auto gh : vec) {
                if (gh != PROSCENIA_VM_HANDLE_NULL) {
                    host->vtable->release_handle(host, gh);
                }
            }
        }
        for (auto& dh : download_handlers_) {
            if (dh && dh->asset_bundle_gc != PROSCENIA_VM_HANDLE_NULL) {
                host->vtable->release_handle(host, dh->asset_bundle_gc);
                dh->asset_bundle_gc = PROSCENIA_VM_HANDLE_NULL;
            }
        }
        for (auto& [ab_nat, ab] : asset_bundles_) {
            (void)ab_nat;
            if (!ab) continue;
            for (auto& [pid, gh] : ab->cached_assets) {
                (void)pid;
                if (gh != PROSCENIA_VM_HANDLE_NULL) {
                    host->vtable->release_handle(host, gh);
                }
            }
            ab->cached_assets.clear();
        }
        for (auto& obj : objects_) {
            if (obj->audio_pcm_buf_gc != PROSCENIA_VM_HANDLE_NULL) {
                host->vtable->release_handle(host, obj->audio_pcm_buf_gc);
                obj->audio_pcm_buf_gc = PROSCENIA_VM_HANDLE_NULL;
                obj->audio_pcm_buf_len = 0;
            }
            if (obj->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                host->vtable->release_handle(host, obj->gc_handle);
                obj->gc_handle = PROSCENIA_VM_HANDLE_NULL;
            }
        }
    }
    clear_immediate_gfx_state(this);
    clear_2d_core_state(this);
    clear_2d_vfx_state(this);
    temp_rt_pool_.clear();
    pending_destroys_.clear();
    player_loop_callbacks_.clear();
    anim_clips_.clear();
    anim_controllers_.clear();
    animators_.clear();
    pd_scene_bindings_.clear();
    pd_exposed_references_.clear();
    timeline_assets_.clear();
    timeline_tracks_.clear();
    anim_playable_assets_.clear();
    control_playable_assets_.clear();
    audio_playable_assets_.clear();
    audio_mixers_.clear();
    audio_listener_volume_ = 1.0f;
    audio_listener_pause_ = false;
    pd_runtime_.clear();
    cls_property_name_ = PROSCENIA_VM_HANDLE_NULL;
    property_name_lookup_attempted_ = false;
    anim_field_cache_.clear();
    clip_pcm_samples_.clear();
    coroutines_.clear();
    pending_async_ops_.clear();
    pending_scene_loads_.clear();
    loaded_scenes_.clear();
    next_scene_handle_ = 1;
    active_scene_handle_ = 0;
    current_materializing_scene_handle_ = 0;
    std::u16string().swap(last_scene_query_utf16_);
    tag_manager_loaded_ = false;
    physics2d_settings_loaded_ = false;
    physics2d_layer_matrix_.fill(0xFFFFFFFFu);
    ignored_collider_pairs_2d_.clear();
    active_triggers_2d_.clear();
    active_collisions_2d_.clear();
    tag_names_.clear();
    layer_names_utf8_.clear();
    layer_names_utf16_.clear();
    pending_video_events_.clear();
    for (auto& [vp, rt] : video_players_) {
        (void)vp;
        if (rt && rt->audio_voice_id != 0u && audio_backend_) {
            audio_backend_->stop_voice(rt->audio_voice_id);
        }
    }
    video_players_.clear();
    ab_request_assets_.clear();
    asset_bundle_manifests_.clear();
    asset_bundles_.clear();
    web_request_by_ptr_.clear();
    web_requests_.clear();
    download_handler_by_ptr_.clear();
    download_handlers_.clear();
    meshes_.clear();
    material_textures_.clear();
    material_tex_offsets_.clear();
    material_tex_scales_.clear();
    material_floats_.clear();
    material_colors_.clear();
    material_ints_.clear();
    renderer_mpbs_.clear();
    std::vector<uint8_t>().swap(last_encoded_png_);
    std::u16string().swap(last_json_utf16_);
    active_rt_ptr_ = nullptr;
    nis_state_ = {};
    input_ = {};
    by_resource_key_.clear();
    by_asset_key_.clear();
    by_ptr_.clear();
    assemblies_.clear();
    classes_.clear();
    objects_.clear();
}

void UnityObjectBridge::ensure_tag_manager_loaded() {
    if (tag_manager_loaded_) return;
    tag_manager_loaded_ = true;
    tag_names_.clear();
    layer_names_utf8_.assign(32u, std::string{});
    layer_names_utf8_[0] = "Default";
    layer_names_utf8_[1] = "TransparentFX";
    layer_names_utf8_[2] = "Ignore Raycast";
    layer_names_utf8_[4] = "Water";
    layer_names_utf8_[5] = "UI";
    if (assets_) {
        if (auto ggm = assets_->load_file("globalgamemanagers"); ggm && ggm.value()) {
            for (const auto& obj : ggm.value()->file.objects) {
                if (obj.class_id != 78) continue;
                if (auto ref = assets_->find_object(*ggm.value(), obj.path_id); ref) {
                    if (auto tm = decode_tag_manager(ref.value().payload,
                                                     ggm.value()->file.header.big_endian);
                        tm) {
                        tag_names_ = tm.value().tags;
                        for (size_t i = 0; i < tm.value().layers.size() && i < 32u; ++i) {
                            layer_names_utf8_[i] = tm.value().layers[i];
                        }
                    }
                }
                break;
            }
        }
    }
    layer_names_utf16_.resize(layer_names_utf8_.size());
    for (size_t i = 0; i < layer_names_utf8_.size(); ++i) {
        layer_names_utf16_[i] = utf8_to_utf16_basic(layer_names_utf8_[i]);
    }
}

std::string UnityObjectBridge::resolve_tag_name(uint16_t tag_id) {
    switch (tag_id) {
    case 0: return "Untagged";
    case 1: return "Respawn";
    case 2: return "Finish";
    case 3: return "EditorOnly";
    case 5: return "MainCamera";
    case 6: return "Player";
    case 7: return "GameController";
    default: break;
    }
    if (tag_id >= 20000u) {
        ensure_tag_manager_loaded();
        const size_t idx = static_cast<size_t>(tag_id - 20000u);
        if (idx < tag_names_.size() && !tag_names_[idx].empty()) {
            return tag_names_[idx];
        }
    }
    return "Untagged";
}

std::string UnityObjectBridge::scene_stem_from_path(std::string_view path) {
    std::string norm(path);
    for (char& ch : norm) {
        if (ch == '\\') ch = '/';
    }
    const size_t slash = norm.rfind('/');
    std::string base = (slash == std::string::npos) ? norm : norm.substr(slash + 1u);
    if (base.size() >= 6u) {
        const std::string tail = to_lower_ascii(base.substr(base.size() - 6u));
        if (tail == ".unity") {
            base.resize(base.size() - 6u);
        }
    }
    return base;
}

const UnityObjectBridge::LoadedSceneEntry* UnityObjectBridge::find_loaded_scene(
    int32_t handle) const noexcept {
    if (handle <= 0) return nullptr;
    for (const auto& entry : loaded_scenes_) {
        if (entry.handle == handle) return &entry;
    }
    return nullptr;
}

bool UnityObjectBridge::resolve_build_scene(std::string_view scene_name, int32_t build_index,
                                            int32_t& out_index, std::string& out_name,
                                            std::string& out_path, std::string& out_file) const {
    if (!assets_) return false;
    const auto& scenes = assets_->build_scenes();

    auto normalize_lower = [](std::string_view sv) {
        std::string s(sv);
        for (char& ch : s) {
            if (ch == '\\') ch = '/';
        }
        return to_lower_ascii(s);
    };
    auto strip_ext = [](std::string s) {
        if (s.size() >= 6u && s.substr(s.size() - 6u) == ".unity") {
            s.resize(s.size() - 6u);
        }
        return s;
    };
    auto fill_from_index = [&](int32_t idx) -> bool {
        if (idx < 0) return false;
        const std::string file = "level" + std::to_string(idx);
        out_index = idx;
        out_file = file;
        if (static_cast<size_t>(idx) < scenes.size()) {
            out_path = scenes[static_cast<size_t>(idx)];
            out_name = scene_stem_from_path(out_path);
        } else {
            out_path = file;
            out_name = file;
        }
        return true;
    };

    if (!scene_name.empty()) {
        const std::string query = normalize_lower(scene_name);
        const std::string query_no_ext = strip_ext(query);
        for (size_t i = 0; i < scenes.size(); ++i) {
            const std::string p_norm = normalize_lower(scenes[i]);
            const std::string p_no_ext = strip_ext(p_norm);
            std::string p_rel = p_no_ext;
            if (p_rel.rfind("assets/", 0) == 0) {
                p_rel = p_rel.substr(7u);
            }
            const std::string stem = to_lower_ascii(scene_stem_from_path(scenes[i]));
            if (query == p_norm || query_no_ext == p_no_ext || query_no_ext == p_rel ||
                query == stem || query_no_ext == stem) {
                return fill_from_index(static_cast<int32_t>(i));
            }
        }
        if (query.rfind("level", 0) == 0 && query.size() > 5u) {
            bool all_digits = true;
            for (size_t i = 5u; i < query.size(); ++i) {
                if (query[i] < '0' || query[i] > '9') {
                    all_digits = false;
                    break;
                }
            }
            if (all_digits) {
                const int32_t parsed = std::atoi(query.c_str() + 5u);
                if (fill_from_index(parsed)) return true;
            }
        }
        if (build_index >= 0) {
            return fill_from_index(build_index);
        }
        return false;
    }

    if (build_index >= 0) {
        if (static_cast<size_t>(build_index) < scenes.size()) {
            return fill_from_index(build_index);
        }
        const std::string file = "level" + std::to_string(build_index);
        if (auto sf = assets_->load_file(file); sf) {
            return fill_from_index(build_index);
        }
    }
    return false;
}

void UnityObjectBridge::mark_dont_destroy_on_load(NativeAssetObject* nat) {
    if (!nat || nat->destroyed) return;
    NativeAssetObject* root_go = (nat->class_id == 1) ? nat : nat->owner_go;
    if (!root_go) {
        nat->dont_destroy_on_load = true;
        nat->scene_handle = -1;
        return;
    }
    std::unordered_set<NativeAssetObject*> guard;
    while (root_go->transform && root_go->transform->parent &&
           root_go->transform->parent->owner_go && guard.insert(root_go).second) {
        root_go = root_go->transform->parent->owner_go;
    }
    std::unordered_set<NativeAssetObject*> visited;
    auto mark = [&](auto&& fn, NativeAssetObject* go, int depth) -> void {
        if (!go || depth > 32 || !visited.insert(go).second) return;
        go->dont_destroy_on_load = true;
        go->scene_handle = -1;
        for (auto* c : go->components) {
            if (!c) continue;
            c->dont_destroy_on_load = true;
            c->scene_handle = -1;
        }
        if (go->transform) {
            for (auto* ch : go->transform->children) {
                if (ch && ch->owner_go) fn(fn, ch->owner_go, depth + 1);
            }
        }
    };
    mark(mark, root_go, 0);
}

void UnityObjectBridge::invoke_scene_manager_callbacks(proscenia_script_host_t* host,
                                                       int32_t loaded_handle, int32_t load_mode,
                                                       int32_t prev_active_handle,
                                                       int32_t new_active_handle) {
    if (!host || !host->vtable || !host->vtable->find_method || !host->vtable->invoke_method) {
        return;
    }
    const auto cls_sm =
        resolve_class(host, "UnityEngine.CoreModule", "UnityEngine.SceneManagement",
                      "SceneManager");
    if (cls_sm == PROSCENIA_VM_HANDLE_NULL) return;

    char err_buf[512] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};

    proscenia_vm_method_t m_loaded = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->find_method(host, cls_sm, "Internal_SceneLoaded", 2u, &m_loaded) ==
            PROSCENIA_SCRIPT_OK &&
        m_loaded != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_value_t args[2]{};
        args[0].kind = PROSCENIA_VAL_I32;
        args[0].as.i32 = loaded_handle;
        args[1].kind = PROSCENIA_VAL_I32;
        args[1].as.i32 = load_mode;
        err_buf[0] = '\0';
        if (host->vtable->invoke_method(host, m_loaded, PROSCENIA_VM_HANDLE_NULL, 2u, args, nullptr,
                                        &err) != PROSCENIA_SCRIPT_OK) {
            log_message(LogLevel::Warning,
                        std::string("SceneManager.Internal_SceneLoaded error: ") + err_buf);
        }
    }

    if (prev_active_handle != new_active_handle) {
        proscenia_vm_method_t m_active = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, cls_sm, "Internal_ActiveSceneChanged", 2u, &m_active) ==
                PROSCENIA_SCRIPT_OK &&
            m_active != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_value_t args[2]{};
            args[0].kind = PROSCENIA_VAL_I32;
            args[0].as.i32 = prev_active_handle;
            args[1].kind = PROSCENIA_VAL_I32;
            args[1].as.i32 = new_active_handle;
            err_buf[0] = '\0';
            if (host->vtable->invoke_method(host, m_active, PROSCENIA_VM_HANDLE_NULL, 2u, args,
                                            nullptr, &err) != PROSCENIA_SCRIPT_OK) {
                log_message(LogLevel::Warning,
                            std::string("SceneManager.Internal_ActiveSceneChanged error: ") +
                                err_buf);
            }
        }
    }
}

void UnityObjectBridge::invoke_scene_unloaded_callback(proscenia_script_host_t* host,
                                                       int32_t unloaded_handle) {
    if (!host || !host->vtable || !host->vtable->find_method || !host->vtable->invoke_method) {
        return;
    }
    const auto cls_sm =
        resolve_class(host, "UnityEngine.CoreModule", "UnityEngine.SceneManagement",
                      "SceneManager");
    if (cls_sm == PROSCENIA_VM_HANDLE_NULL) return;
    proscenia_vm_method_t m_unloaded = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->find_method(host, cls_sm, "Internal_SceneUnloaded", 1u, &m_unloaded) ==
            PROSCENIA_SCRIPT_OK &&
        m_unloaded != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_value_t arg{};
        arg.kind = PROSCENIA_VAL_I32;
        arg.as.i32 = unloaded_handle;
        char err_buf[512] = {};
        proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
        if (host->vtable->invoke_method(host, m_unloaded, PROSCENIA_VM_HANDLE_NULL, 1u, &arg,
                                        nullptr, &err) != PROSCENIA_SCRIPT_OK) {
            log_message(LogLevel::Warning,
                        std::string("SceneManager.Internal_SceneUnloaded error: ") + err_buf);
        }
    }
}

void UnityObjectBridge::unload_scene_by_handle(proscenia_script_host_t* host, int32_t handle) {
    if (handle <= 0) return;
    std::vector<NativeAssetObject*> roots;
    for (auto& obj : objects_) {
        NativeAssetObject* go = obj.get();
        if (!go || go->destroyed || go->is_prefab_template || go->class_id != 1) continue;
        if (go->dont_destroy_on_load || go->scene_handle != handle) continue;
        if (!go->transform || !go->transform->parent) {
            roots.push_back(go);
        }
    }
    for (auto* go : roots) {
        destroy_native_object(host, go);
    }
    std::vector<NativeAssetObject*> stragglers;
    for (auto& obj : objects_) {
        NativeAssetObject* go = obj.get();
        if (!go || go->destroyed || go->is_prefab_template || go->class_id != 1) continue;
        if (go->dont_destroy_on_load || go->scene_handle != handle) continue;
        stragglers.push_back(go);
    }
    for (auto* go : stragglers) {
        destroy_native_object(host, go);
    }
    loaded_scenes_.erase(
        std::remove_if(loaded_scenes_.begin(), loaded_scenes_.end(),
                       [handle](const LoadedSceneEntry& e) { return e.handle == handle; }),
        loaded_scenes_.end());
    if (active_scene_handle_ == handle) {
        active_scene_handle_ = loaded_scenes_.empty() ? 0 : loaded_scenes_.front().handle;
    }
    invoke_scene_unloaded_callback(host, handle);
}

void UnityObjectBridge::execute_scene_load(proscenia_script_host_t* host, PendingSceneLoad& req) {
    const int32_t prev_active_handle = active_scene_handle_;
    if (req.load_mode == 0) {
        std::vector<NativeAssetObject*> roots;
        for (auto& obj : objects_) {
            NativeAssetObject* go = obj.get();
            if (!go || go->destroyed || go->is_prefab_template || go->class_id != 1) continue;
            if (go->dont_destroy_on_load || go->scene_handle == -1) continue;
            if (!go->transform || !go->transform->parent) {
                roots.push_back(go);
            }
        }
        for (auto* go : roots) {
            destroy_native_object(host, go);
        }
        std::vector<NativeAssetObject*> stragglers;
        for (auto& obj : objects_) {
            NativeAssetObject* go = obj.get();
            if (!go || go->destroyed || go->is_prefab_template || go->class_id != 1) continue;
            if (go->dont_destroy_on_load || go->scene_handle == -1 || go->scene_handle <= 0) {
                continue;
            }
            stragglers.push_back(go);
        }
        for (auto* go : stragglers) {
            destroy_native_object(host, go);
        }
        loaded_scenes_.clear();
    }

    LoadedSceneEntry entry{};
    entry.handle = next_scene_handle_++;
    entry.build_index = req.target_build_index;
    entry.name = req.target_scene_name;
    entry.path = req.target_scene_path;
    entry.file_name = req.target_file_name;
    entry.name_utf16 = utf8_to_utf16_basic(entry.name);
    entry.path_utf16 = utf8_to_utf16_basic(entry.path);
    entry.is_loaded = true;
    loaded_scenes_.push_back(std::move(entry));
    const int32_t loaded_handle = loaded_scenes_.back().handle;

    const int32_t prev_mat_handle = current_materializing_scene_handle_;
    current_materializing_scene_handle_ = loaded_handle;
    const size_t gos = materialize_scene(host, req.target_file_name);
    current_materializing_scene_handle_ = prev_mat_handle;

    if (req.load_mode == 0 || active_scene_handle_ == 0) {
        active_scene_handle_ = loaded_handle;
    }

    log_message(LogLevel::Info,
                "[SCENE] loaded name=" + req.target_scene_name + " file=" + req.target_file_name +
                    " build_index=" + std::to_string(req.target_build_index) +
                    " mode=" + std::to_string(req.load_mode) +
                    " handle=" + std::to_string(loaded_handle) +
                    " gos=" + std::to_string(gos));

    awaken_instantiated_behaviours(host);
    invoke_scene_manager_callbacks(host, loaded_handle, req.load_mode, prev_active_handle,
                                   active_scene_handle_);

    if (req.op_native && !req.op_native->destroyed) {
        req.op_native->async_op_progress = 1.0f;
        req.op_native->async_op_done = true;
    }
    if (req.op_gc_handle != PROSCENIA_VM_HANDLE_NULL) {
        const auto cls_op =
            resolve_class(host, "UnityEngine.CoreModule", "UnityEngine", "AsyncOperation");
        proscenia_vm_method_t m_complete = PROSCENIA_VM_HANDLE_NULL;
        if (cls_op != PROSCENIA_VM_HANDLE_NULL) {
            (void)host->vtable->find_method(host, cls_op, "InvokeCompletionEvent", 0u, &m_complete);
        }
        proscenia_vm_object_t op_obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle &&
            host->vtable->resolve_handle(host, req.op_gc_handle, &op_obj) == PROSCENIA_SCRIPT_OK &&
            op_obj != PROSCENIA_VM_HANDLE_NULL && m_complete != PROSCENIA_VM_HANDLE_NULL) {
            char err_buf[512] = {};
            proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
            if (host->vtable->invoke_method(host, m_complete, op_obj, 0u, nullptr, nullptr, &err) !=
                PROSCENIA_SCRIPT_OK) {
                log_message(LogLevel::Error,
                            std::string("SceneLoad AsyncOperation.InvokeCompletionEvent error: ") +
                                err_buf);
            }
        }
        if (host->vtable->release_handle) {
            host->vtable->release_handle(host, req.op_gc_handle);
        }
        req.op_gc_handle = PROSCENIA_VM_HANDLE_NULL;
    }
}

size_t UnityObjectBridge::materialize_scene(proscenia_script_host_t* host,
                                            const std::string& scene_file_name) {
    if (!host || !assets_ || scene_file_name.empty()) return 0u;
    auto sf_r = assets_->load_file(scene_file_name);
    if (!sf_r) return 0u;
    const auto* sf = sf_r.value();

    int32_t target_handle = current_materializing_scene_handle_;
    bool created_entry = false;
    if (target_handle <= 0) {
        int32_t idx = -1;
        std::string sname = scene_file_name;
        std::string spath = scene_file_name;
        std::string sfile = scene_file_name;
        (void)resolve_build_scene(scene_file_name, -1, idx, sname, spath, sfile);
        LoadedSceneEntry entry{};
        entry.handle = next_scene_handle_++;
        entry.build_index = idx;
        entry.name = sname;
        entry.path = spath;
        entry.file_name = scene_file_name;
        entry.name_utf16 = utf8_to_utf16_basic(entry.name);
        entry.path_utf16 = utf8_to_utf16_basic(entry.path);
        entry.is_loaded = true;
        loaded_scenes_.push_back(std::move(entry));
        target_handle = loaded_scenes_.back().handle;
        if (active_scene_handle_ == 0) {
            active_scene_handle_ = target_handle;
        }
        created_entry = true;
    }
    const int32_t prev_mat_handle = current_materializing_scene_handle_;
    current_materializing_scene_handle_ = target_handle;

    size_t count = 0u;
    char err_buf[256] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    for (const auto& obj : sf->file.objects) {
        if (obj.class_id != 1) continue;
        auto pl_r = sf->file.object_payload(sf->raw_bytes, obj);
        if (!pl_r) continue;
        ResolvedAssetRef ref{sf, &obj, pl_r.value()};
        if (auto mat = materialize_object(host, ref, &err, 0); mat && mat.value()) {
            ++count;
        }
    }
    current_materializing_scene_handle_ = prev_mat_handle;
    (void)created_entry;
    return count;
}

const NativeAssetObject* UnityObjectBridge::find_relative_transform(
    const NativeAssetObject* base, std::u16string_view path, bool active_only) noexcept {
    if (!base) return nullptr;
    const auto* cur = (base->class_id == 1) ? base->transform : base;
    if (!cur) return nullptr;
    if (path.empty()) return cur;

    // Unity Transform.Find treats paths strictly relative to base (leading '/' does not jump to root).
    size_t pos = 0;
    if (path[0] == u'/') {
        return nullptr;
    }
    while (pos < path.size() && cur) {
        const size_t slash = path.find(u'/', pos);
        const std::u16string_view seg = (slash == std::u16string_view::npos)
                                            ? path.substr(pos)
                                            : path.substr(pos, slash - pos);
        pos = (slash == std::u16string_view::npos) ? path.size() : slash + 1;
        if (seg.empty() || seg == u".") continue;
        if (seg == u"..") {
            cur = cur->parent;
            continue;
        }
        const NativeAssetObject* next = nullptr;
        for (const auto* ch : cur->children) {
            if (!ch) continue;
            const auto* go = ch->owner_go;
            if (active_only && go && !go->active_self) continue;
            const std::u16string& name =
                (go && !go->name_utf16.empty()) ? go->name_utf16 : ch->name_utf16;
            if (name == seg) {
                next = ch;
                break;
            }
        }
        cur = next;
    }
    return cur;
}

void UnityObjectBridge::awaken_hierarchy_immediate(proscenia_script_host_t* host,
                                                   NativeAssetObject* root) {
    if (!host || !root || !host->vtable || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    NativeAssetObject* root_go = (root->class_id == 1) ? root : root->owner_go;
    if (!root_go) return;
    std::vector<NativeAssetObject*> behaviours;
    std::vector<NativeAssetObject*> directors;
    std::unordered_set<NativeAssetObject*> visited;
    auto collect = [&](auto&& fn, NativeAssetObject* go, int depth) -> void {
        if (!go || depth > 32 || !visited.insert(go).second) return;
        for (auto* c : go->components) {
            if (!c || c->is_prefab_template) continue;
            if (c->class_id == 114 && c->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                behaviours.push_back(c);
            } else if (c->class_id == 320) {
                directors.push_back(c);
            }
        }
        if (go->transform) {
            for (auto* ch : go->transform->children) {
                if (ch && ch->owner_go) fn(fn, ch->owner_go, depth + 1);
            }
        }
    };
    collect(collect, root_go, 0);
    for (auto* pd : directors) {
        if (!pd->owner_go || !is_go_hierarchy_active(pd->owner_go)) continue;
        if (pd->enabled && pd->pd_play_on_awake && pd->pd_state == 0 && !pd->pd_done) {
            pd->pd_state = 1;
            pd->pd_time = pd->pd_initial_time;
            pd->pd_prev_time = pd->pd_initial_time;
            pd->pd_evaluated_initial = true;
            if (pd->pd_duration <= 0.0) {
                pd->pd_duration = resolve_playable_director_duration(host, pd);
            }
            const auto b_it = pd_scene_bindings_.find(pd);
            const size_t b_cnt = (b_it != pd_scene_bindings_.end()) ? b_it->second.size() : 0u;
            log_message(LogLevel::Info,
                        "[PD] start " + (pd->owner_go ? pd->owner_go->name_utf8 : pd->name_utf8) +
                            " dur=" + std::to_string(pd->pd_duration) +
                            " bindings=" + std::to_string(b_cnt));
            evaluate_playable_director(host, pd, pd->pd_time);
        }
    }

    auto invoke_phase = [&](const char* method_name, int phase) {
        for (auto* nat : behaviours) {
            if (!nat->owner_go || !is_go_hierarchy_active(nat->owner_go)) continue;
            if (phase == 0 && nat->awake_called) continue;
            if (phase == 1 && (!nat->enabled || nat->on_enable_called)) continue;
            if (phase == 0) nat->awake_called = true;
            else nat->on_enable_called = true;

            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, nat->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
                obj == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
                cls == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, cls, method_name, 0u, &m) == PROSCENIA_SCRIPT_OK &&
                m != PROSCENIA_VM_HANDLE_NULL) {
                char err_buf[512] = {};
                proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
                proscenia_value_t start_ret{};
                if (host->vtable->invoke_method(host, m, obj, 0u, nullptr,
                                                phase == 2 ? &start_ret : nullptr,
                                                &err) != PROSCENIA_SCRIPT_OK) {
                    log_message(LogLevel::Warning,
                                std::string("Behaviour.") + method_name + " warning (" +
                                    nat->script_full_name + "): " + err_buf);
                } else if (phase == 2 && start_ret.kind == PROSCENIA_VAL_OBJECT &&
                           start_ret.as.obj != PROSCENIA_VM_HANDLE_NULL) {
                    // Per Unity MonoBehaviour.Start docs, Start() may return IEnumerator
                    // to run automatically as a coroutine on the behaviour.
                    proscenia_vm_class_t rcls = PROSCENIA_VM_HANDLE_NULL;
                    if (host->vtable->get_object_class(host, start_ret.as.obj, &rcls) ==
                            PROSCENIA_SCRIPT_OK &&
                        find_ienumerator_move_next(host, rcls) != PROSCENIA_VM_HANDLE_NULL) {
                        (void)start_coroutine_enumerator(host, nat, start_ret.as.obj, "Start",
                                                         nullptr);
                    }
                }
            }
        }
    };
    invoke_phase("Awake", 0);
    invoke_phase("OnEnable", 1);
}

void UnityObjectBridge::pump_async_operations(proscenia_script_host_t* host) {
    if (!host || !host->vtable || !host->vtable->resolve_handle || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    if (!pending_video_events_.empty() && host->vtable->get_object_class) {
        std::vector<PendingVideoEvent> vbatch;
        vbatch.swap(pending_video_events_);
        std::vector<PendingVideoEvent> next_vbatch;
        for (auto ev : vbatch) {
            if (!ev.native || ev.native->vp_generation != ev.generation) continue;
            if (ev.delay_ticks > 0) {
                --ev.delay_ticks;
                next_vbatch.push_back(ev);
                continue;
            }
            if (!ev.native->vp_has_real_decoder) {
                if (ev.kind == VideoEventKind::Started) {
                    ev.native->vp_time = 0.05;
                } else if (ev.kind == VideoEventKind::LoopPointReached && !ev.native->vp_loop) {
                    ev.native->vp_time = 0.25;
                    ev.native->vp_playing = false;
                }
            }
            const char* cb_name = nullptr;
            uint32_t cb_argc = 1u;
            if (ev.kind == VideoEventKind::PrepareCompleted) {
                cb_name = "InvokePrepareCompletedCallback_Internal";
            } else if (ev.kind == VideoEventKind::Started) {
                cb_name = "InvokeStartedCallback_Internal";
            } else if (ev.kind == VideoEventKind::FrameReady) {
                cb_name = "InvokeFrameReadyCallback_Internal";
                cb_argc = 2u;
            } else {
                cb_name = "InvokeLoopPointReachedCallback_Internal";
            }
            if (ev.native->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t vp_obj = PROSCENIA_VM_HANDLE_NULL;
                proscenia_vm_class_t vp_cls = PROSCENIA_VM_HANDLE_NULL;
                proscenia_vm_method_t m_cb = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->resolve_handle(host, ev.native->gc_handle, &vp_obj) ==
                        PROSCENIA_SCRIPT_OK &&
                    vp_obj != PROSCENIA_VM_HANDLE_NULL &&
                    host->vtable->get_object_class(host, vp_obj, &vp_cls) == PROSCENIA_SCRIPT_OK &&
                    host->vtable->find_method(host, vp_cls, cb_name, cb_argc, &m_cb) ==
                        PROSCENIA_SCRIPT_OK &&
                    m_cb != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_value_t args[2]{};
                    args[0].kind = PROSCENIA_VAL_OBJECT;
                    args[0].as.obj = vp_obj;
                    args[1].kind = PROSCENIA_VAL_I64;
                    args[1].as.i64 = ev.frame_index;
                    char err_buf[512] = {};
                    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
                    const auto st = host->vtable->invoke_method(host, m_cb, PROSCENIA_VM_HANDLE_NULL,
                                                                cb_argc, args, nullptr, &err);
                    if (st != PROSCENIA_SCRIPT_OK) {
                        log_message(LogLevel::Warning,
                                    std::string("VideoPlayer callback ") + cb_name +
                                        " error: " + err_buf);
                    }
                } else {
                    log_message(LogLevel::Warning,
                                std::string("VideoPlayer callback not found: ") + cb_name);
                }
            } else {
                log_message(LogLevel::Warning,
                            std::string("VideoPlayer missing gc_handle for ") + cb_name);
            }
            if (!ev.native->vp_has_real_decoder) {
                if (ev.kind == VideoEventKind::Started && ev.native->vp_playing &&
                    !ev.native->vp_loop) {
                    // Keep vp_playing true through several frames so scripts polling isPlaying
                    // reliably observe true -> false before LoopPointReached fires.
                    next_vbatch.push_back(
                        {ev.native, VideoEventKind::LoopPointReached, ev.generation, 8, -1});
                }
                if (ev.kind == VideoEventKind::PrepareCompleted && ev.native->vp_playing &&
                    !ev.native->vp_loop) {
                    next_vbatch.push_back(
                        {ev.native, VideoEventKind::Started, ev.generation, 2, -1});
                }
            }
        }
        for (const auto& nv : next_vbatch) {
            pending_video_events_.push_back(nv);
        }
    }
    if (!pending_scene_loads_.empty()) {
        std::vector<PendingSceneLoad> sl_batch;
        sl_batch.swap(pending_scene_loads_);
        std::vector<PendingSceneLoad> sl_deferred;
        for (auto& req : sl_batch) {
            if (!req.op_native || req.op_native->destroyed) {
                if (req.op_gc_handle != PROSCENIA_VM_HANDLE_NULL && host->vtable->release_handle) {
                    host->vtable->release_handle(host, req.op_gc_handle);
                }
                req.op_gc_handle = PROSCENIA_VM_HANDLE_NULL;
                continue;
            }
            if (!req.must_complete_next_frame && !req.op_native->async_op_allow_activation) {
                req.op_native->async_op_progress = 0.9f;
                req.op_native->async_op_done = false;
                sl_deferred.push_back(std::move(req));
                continue;
            }
            execute_scene_load(host, req);
        }
        if (!sl_deferred.empty()) {
            pending_scene_loads_.insert(pending_scene_loads_.begin(),
                                        std::make_move_iterator(sl_deferred.begin()),
                                        std::make_move_iterator(sl_deferred.end()));
        }
    }
    if (pending_async_ops_.empty()) {
        return;
    }
    const auto cls_op = resolve_class(host, "UnityEngine.CoreModule", "UnityEngine",
                                      "AsyncOperation");
    proscenia_vm_method_t m_complete = PROSCENIA_VM_HANDLE_NULL;
    if (cls_op != PROSCENIA_VM_HANDLE_NULL) {
        (void)host->vtable->find_method(host, cls_op, "InvokeCompletionEvent", 0u, &m_complete);
    }
    std::vector<PendingAsyncOp> batch;
    batch.swap(pending_async_ops_);
    for (auto& op : batch) {
        if (op.native && op.native->owner_go) {
            awaken_hierarchy_immediate(host, op.native->owner_go);
        }
        if (op.op_gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t op_obj = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, op.op_gc_handle, &op_obj) == PROSCENIA_SCRIPT_OK &&
                op_obj != PROSCENIA_VM_HANDLE_NULL && m_complete != PROSCENIA_VM_HANDLE_NULL) {
                char err_buf[512] = {};
                proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
                const auto st =
                    host->vtable->invoke_method(host, m_complete, op_obj, 0u, nullptr, nullptr, &err);
                if (st != PROSCENIA_SCRIPT_OK) {
                    log_message(LogLevel::Error,
                                std::string("AsyncOperation.InvokeCompletionEvent error: ") + err_buf);
                }
            }
            if (host->vtable->release_handle) {
                host->vtable->release_handle(host, op.op_gc_handle);
            }
        }
    }
}

void UnityObjectBridge::set_mouse_button(int button, bool down) noexcept {
    if (button < 0 || button >= 5) return;
    // Public Unity API: KeyCode.Mouse0..Mouse4 (323..327) mirror mouse button state.
    const int mouse_keycode = 323 + button;
    if (down && !input_.mouse_held[button]) {
        input_.mouse_down[button] = true;
        input_.keys_down.insert(mouse_keycode);
        input_.any_key_down = true;
        if (button == 0) {
            input_.touch_down_x = input_.mouse_x;
            input_.touch_down_y = input_.mouse_y;
            input_.prev_mouse_x = input_.mouse_x;
            input_.prev_mouse_y = input_.mouse_y;
            input_.touch_moved = false;
        }
    } else if (!down && input_.mouse_held[button]) {
        input_.mouse_up[button] = true;
        input_.keys_up.insert(mouse_keycode);
    }
    input_.mouse_held[button] = down;
    if (down) {
        input_.keys_held.insert(mouse_keycode);
    } else {
        input_.keys_held.erase(mouse_keycode);
    }
}

void UnityObjectBridge::set_key(int unity_keycode, bool down) noexcept {
    if (down) {
        if (!input_.keys_held.contains(unity_keycode)) {
            input_.keys_down.insert(unity_keycode);
            input_.any_key_down = true;
        }
        input_.keys_held.insert(unity_keycode);
    } else {
        if (input_.keys_held.contains(unity_keycode)) {
            input_.keys_up.insert(unity_keycode);
        }
        input_.keys_held.erase(unity_keycode);
    }
}

void UnityObjectBridge::release_all_keys() noexcept {
    for (int kc : input_.keys_held) {
        input_.keys_up.insert(kc);
        if (kc >= 323 && kc <= 327) {
            const int btn = kc - 323;
            if (input_.mouse_held[btn]) {
                input_.mouse_up[btn] = true;
                input_.mouse_held[btn] = false;
            }
        }
    }
    input_.keys_held.clear();
    input_.keys_down.clear();
    input_.any_key_down = false;
}

double UnityObjectBridge::nis_current_time_sec() noexcept {
    static const auto t0 = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

void UnityObjectBridge::pump_native_input(proscenia_script_host_t* host) {
    if (!host || !host->vtable) return;
    auto& st = nis_state_;
    if (!st.has_device_cb || st.pumping) return;
    st.pumping = true;
    struct PumpGuard {
        bool& flag;
        ~PumpGuard() { flag = false; }
    } guard{st.pumping};

    const double now_t = nis_current_time_sec();

    if (st.m_notify_upd == PROSCENIA_VM_HANDLE_NULL && host->vtable->find_method &&
        host->vtable->invoke_method) {
        st.nis_cls = resolve_class(host, "UnityEngine.InputModule", "UnityEngineInternal.Input",
                                   "NativeInputSystem");
        if (st.nis_cls != PROSCENIA_VM_HANDLE_NULL) {
            (void)host->vtable->find_method(host, st.nis_cls, "NotifyDeviceDiscovered", 2u,
                                            &st.m_notify_dev);
            (void)host->vtable->find_method(host, st.nis_cls, "NotifyBeforeUpdate", 1u,
                                            &st.m_notify_before);
            (void)host->vtable->find_method(host, st.nis_cls, "NotifyUpdate", 2u, &st.m_notify_upd);
        }
    }

    if (!st.devices_notified && st.m_notify_dev != PROSCENIA_VM_HANDLE_NULL &&
        host->vtable->invoke_method && host->vtable->create_string) {
        st.devices_notified = true;
        auto send_dev = [&](int32_t dev_id, const char* desc_json) {
            proscenia_vm_object_t s_obj = PROSCENIA_VM_HANDLE_NULL;
            const proscenia_utf8_view_t desc_view{desc_json, std::strlen(desc_json)};
            if (host->vtable->create_string(host, desc_view, &s_obj, nullptr) !=
                    PROSCENIA_SCRIPT_OK ||
                s_obj == PROSCENIA_VM_HANDLE_NULL) {
                return;
            }
            proscenia_value_t args[2]{};
            args[0].kind = PROSCENIA_VAL_I32;
            args[0].as.i32 = dev_id;
            args[1].kind = PROSCENIA_VAL_OBJECT;
            args[1].as.obj = s_obj;
            char eb[128] = {};
            proscenia_error_buf_t ebuf{eb, sizeof(eb)};
            const auto st_call = host->vtable->invoke_method(
                host, st.m_notify_dev, PROSCENIA_VM_HANDLE_NULL, 2u, args, nullptr, &ebuf);
            if (st_call != PROSCENIA_SCRIPT_OK) {
                log_message(LogLevel::Warning,
                            "[NIS] NotifyDeviceDiscovered id=" + std::to_string(dev_id) +
                                " err=" + eb);
            }
        };
        // InputDeviceDescription JSON maps `type` -> `deviceClass` ("Mouse" / "Keyboard").
        send_dev(1, "{\"interface\":\"\",\"type\":\"Mouse\",\"product\":\"Mouse\"}");
        send_dev(2, "{\"interface\":\"\",\"type\":\"Keyboard\",\"product\":\"Keyboard\"}");
    }

    if (!st.devices_notified || st.m_notify_upd == PROSCENIA_VM_HANDLE_NULL ||
        !host->vtable->invoke_method) {
        return;
    }

    const bool b0 = input_.mouse_held[0] || input_.mouse_down[0];
    const bool b1 = input_.mouse_held[1] || input_.mouse_down[1];
    const bool b2 = input_.mouse_held[2] || input_.mouse_down[2];
    const float mx = input_.mouse_x;
    const float my = input_.mouse_y;
    const float sx = input_.scroll_x;
    const float sy = input_.scroll_y;
    // Map legacy UnityEngine.KeyCode set into public UnityEngine.InputSystem.Key bitmask.
    uint8_t cur_keys[14]{};
    auto set_nis_key = [&](uint32_t nis_key) {
        if (nis_key > 0u && nis_key < 112u) {
            cur_keys[nis_key >> 3u] |= static_cast<uint8_t>(1u << (nis_key & 7u));
        }
    };
    auto map_keycode_to_nis = [](int kc) noexcept -> uint32_t {
        if (kc >= 'a' && kc <= 'z') return static_cast<uint32_t>(15 + (kc - 'a'));
        if (kc >= '1' && kc <= '9') return static_cast<uint32_t>(41 + (kc - '1'));
        if (kc >= 282 && kc <= 293) return static_cast<uint32_t>(94 + (kc - 282)); // F1..F12
        switch (kc) {
            case 32: return 1u;   // Space
            case 13: return 2u;   // Enter
            case 9: return 3u;    // Tab
            case 96: return 4u;   // Backquote
            case 39: return 5u;   // Quote
            case 59: return 6u;   // Semicolon
            case 44: return 7u;   // Comma
            case 46: return 8u;   // Period
            case 47: return 9u;   // Slash
            case 92: return 10u;  // Backslash
            case 91: return 11u;  // LeftBracket
            case 93: return 12u;  // RightBracket
            case 45: return 13u;  // Minus
            case 61: return 14u;  // Equals
            case '0': return 50u; // Digit0
            case 304: return 51u; // LeftShift
            case 303: return 52u; // RightShift
            case 308: return 53u; // LeftAlt
            case 307: return 54u; // RightAlt
            case 306: return 55u; // LeftCtrl
            case 305: return 56u; // RightCtrl
            case 310: return 57u; // LeftMeta
            case 309: return 58u; // RightMeta
            case 27: return 60u;  // Escape
            case 276: return 61u; // LeftArrow
            case 275: return 62u; // RightArrow
            case 273: return 63u; // UpArrow
            case 274: return 64u; // DownArrow
            case 8: return 65u;   // Backspace
            case 281: return 66u; // PageDown
            case 280: return 67u; // PageUp
            case 278: return 68u; // Home
            case 279: return 69u; // End
            case 277: return 70u; // Insert
            case 127: return 71u; // Delete
            case 271: return 77u; // NumpadEnter
            default: return 0u;
        }
    };
    for (int kc : input_.keys_held) set_nis_key(map_keycode_to_nis(kc));
    for (int kc : input_.keys_down) set_nis_key(map_keycode_to_nis(kc));

    const bool mouse_dirty =
        (b0 != st.last_btn0 || b1 != st.last_btn1 || b2 != st.last_btn2 ||
         std::fabs(mx - st.last_mx) > 0.5f || std::fabs(my - st.last_my) > 0.5f ||
         std::fabs(sx - st.last_scroll_x) > 1e-4f || std::fabs(sy - st.last_scroll_y) > 1e-4f);
    const bool key_dirty = (std::memcmp(cur_keys, st.last_keys, sizeof(cur_keys)) != 0);

    if (!mouse_dirty && !key_dirty && !st.needs_empty_flush) {
        return;
    }

    struct NativeEventBuf {
        void* event_buffer;
        int32_t event_count;
        int32_t size_in_bytes;
        int32_t capacity_in_bytes;
    };
    alignas(8) uint8_t raw_buf[128]{};
    int32_t ev_cnt = 0;
    int32_t ev_off = 0;

    if (mouse_dirty || key_dirty) {
#pragma pack(push, 1)
        struct MouseStateEv {
            uint32_t type;
            uint16_t size_in_bytes;
            uint16_t device_id;
            double time;
            uint32_t event_id;
            uint32_t state_format;
            float pos_x;
            float pos_y;
            float delta_x;
            float delta_y;
            float scroll_x;
            float scroll_y;
            uint16_t buttons;
            uint16_t display_index;
            uint16_t click_count;
            uint16_t pad_align;
        };
        struct KeyStateEv {
            uint32_t type;
            uint16_t size_in_bytes;
            uint16_t device_id;
            double time;
            uint32_t event_id;
            uint32_t state_format;
            uint8_t keys[14];
            uint16_t pad_align;
        };
#pragma pack(pop)
        // UnityEngine.InputSystem.Utilities.FourCC packs (a<<24)|(b<<16)|(c<<8)|d.
        constexpr uint32_t kFourCC_STAT = 0x53544154u;
        constexpr uint32_t kFourCC_MOUS = 0x4D4F5553u;
        constexpr uint32_t kFourCC_KEYS = 0x4B455953u;
        if (mouse_dirty) {
            MouseStateEv mev{};
            mev.type = kFourCC_STAT;
            mev.size_in_bytes = 54u;
            mev.device_id = 1u;
            mev.time = now_t;
            mev.event_id = st.next_event_id++;
            mev.state_format = kFourCC_MOUS;
            mev.pos_x = mx;
            mev.pos_y = my;
            mev.delta_x = (st.last_mx >= 0.0f) ? (mx - st.last_mx) : 0.0f;
            mev.delta_y = (st.last_my >= 0.0f) ? (my - st.last_my) : 0.0f;
            mev.scroll_x = sx;
            mev.scroll_y = sy;
            mev.buttons =
                static_cast<uint16_t>((b0 ? 1u : 0u) | (b1 ? 2u : 0u) | (b2 ? 4u : 0u));
            mev.display_index = 0u;
            mev.click_count = (b0 && !st.last_btn0) ? 1u : 0u;
            static const bool trace_in = (std::getenv("PROSCENIA_TRACE_INPUT") != nullptr);
            if (trace_in) {
                std::fprintf(stderr,
                             "[NIS] pump dirty=(m=%d,k=%d,flush=%d) pos=(%.1f,%.1f) "
                             "delta=(%.1f,%.1f) b0=%d last_b0=%d cc=%u t=%.3f\n",
                             mouse_dirty ? 1 : 0, key_dirty ? 1 : 0,
                             st.needs_empty_flush ? 1 : 0, mx, my, mev.delta_x, mev.delta_y,
                             b0 ? 1 : 0, st.last_btn0 ? 1 : 0, mev.click_count, now_t);
            }
            std::memcpy(raw_buf + ev_off, &mev, sizeof(mev));
            ev_off += static_cast<int32_t>(sizeof(mev));
            ++ev_cnt;
            st.last_btn0 = b0;
            st.last_btn1 = b1;
            st.last_btn2 = b2;
            st.last_mx = mx;
            st.last_my = my;
            st.last_scroll_x = sx;
            st.last_scroll_y = sy;
        }
        if (key_dirty) {
            KeyStateEv kev{};
            kev.type = kFourCC_STAT;
            kev.size_in_bytes = 38u;
            kev.device_id = 2u;
            kev.time = now_t;
            kev.event_id = st.next_event_id++;
            kev.state_format = kFourCC_KEYS;
            std::memcpy(kev.keys, cur_keys, sizeof(cur_keys));
            std::memcpy(raw_buf + ev_off, &kev, sizeof(kev));
            ev_off += static_cast<int32_t>(sizeof(kev));
            ++ev_cnt;
            std::memcpy(st.last_keys, cur_keys, sizeof(cur_keys));
        }
        // Schedule a 0-event follow-up update on the next frame so InputSystem flips
        // previousState <- currentState and clears wasPressedThisFrame/wasReleasedThisFrame,
        // delta, and scroll after exactly one frame.
        st.needs_empty_flush = true;
    } else {
        static const bool trace_in = (std::getenv("PROSCENIA_TRACE_INPUT") != nullptr);
        if (trace_in) {
            std::fprintf(stderr,
                         "[NIS] pump dirty=(m=0,k=0,flush=1) pos=(%.1f,%.1f) "
                         "delta=(0.0,0.0) b0=%d last_b0=%d cc=0 t=%.3f\n",
                         mx, my, b0 ? 1 : 0, st.last_btn0 ? 1 : 0, now_t);
        }
        st.needs_empty_flush = false;
    }

    if (st.m_notify_before != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_value_t bargs[1]{};
        bargs[0].kind = PROSCENIA_VAL_I32;
        bargs[0].as.i32 = 1; // NativeInputUpdateType.Dynamic
        (void)host->vtable->invoke_method(host, st.m_notify_before, PROSCENIA_VM_HANDLE_NULL, 1u,
                                          bargs, nullptr, nullptr);
    }
    NativeEventBuf nbuf{raw_buf, ev_cnt, ev_off, static_cast<int32_t>(sizeof(raw_buf))};
    proscenia_value_t uargs[2]{};
    uargs[0].kind = PROSCENIA_VAL_I32;
    uargs[0].as.i32 = 1; // NativeInputUpdateType.Dynamic
    uargs[1].kind = PROSCENIA_VAL_PTR;
    uargs[1].as.ptr = &nbuf;
    char eb[128] = {};
    proscenia_error_buf_t ebuf{eb, sizeof(eb)};
    const auto st_u = host->vtable->invoke_method(host, st.m_notify_upd, PROSCENIA_VM_HANDLE_NULL,
                                                  2u, uargs, nullptr, &ebuf);
    if (st_u != PROSCENIA_SCRIPT_OK) {
        log_message(LogLevel::Warning, std::string("[NIS] NotifyUpdate failed: ") + eb);
    }
}

void UnityObjectBridge::end_input_frame() noexcept {
    for (int i = 0; i < 5; ++i) {
        input_.mouse_down[i] = false;
        input_.mouse_up[i] = false;
    }
    input_.prev_mouse_x = input_.mouse_x;
    input_.prev_mouse_y = input_.mouse_y;
    input_.touch_moved = false;
    input_.keys_down.clear();
    input_.keys_up.clear();
    input_.any_key_down = false;
    input_.scroll_x = 0.0f;
    input_.scroll_y = 0.0f;
}

void bridge_detail::invoke_behaviour_sync_phase(proscenia_script_host_t* host,
                                                NativeAssetObject* comp,
                                                const char* method_name) {
    if (!host || !comp || !host->vtable->resolve_handle || !host->vtable->get_object_class ||
        !host->vtable->find_method || !host->vtable->invoke_method ||
        comp->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
        return;
    }
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, comp->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
        obj == PROSCENIA_VM_HANDLE_NULL) {
        return;
    }
    proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
        cls == PROSCENIA_VM_HANDLE_NULL) {
        return;
    }
    proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->find_method(host, cls, method_name, 0u, &m) == PROSCENIA_SCRIPT_OK &&
        m != PROSCENIA_VM_HANDLE_NULL) {
        char err_buf[512] = {};
        proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
        if (host->vtable->invoke_method(host, m, obj, 0u, nullptr, nullptr, &err) !=
            PROSCENIA_SCRIPT_OK) {
            log_message(LogLevel::Warning, std::string("Behaviour.") + method_name + " warning (" +
                                               comp->script_full_name + "): " + err_buf);
        }
    }
}

void bridge_detail::wake_go_subtree_on_activate(proscenia_script_host_t* host, NativeAssetObject* go_nat, int depth) {
    if (!host || !go_nat || go_nat->is_prefab_template || depth > 16) return;
    if (!go_nat->active_self) return;
    const auto comps = go_nat->components;
    for (auto* comp : comps) {
        if (!comp || comp->class_id != 114 || comp->is_prefab_template) continue;
        if (!comp->awake_called) {
            comp->awake_called = true;
            invoke_behaviour_sync_phase(host, comp, "Awake");
        }
        if (comp->enabled && !comp->on_enable_called) {
            comp->on_enable_called = true;
            invoke_behaviour_sync_phase(host, comp, "OnEnable");
        }
    }
    if (go_nat->transform) {
        const auto children = go_nat->transform->children;
        for (auto* ch_tr : children) {
            if (ch_tr && ch_tr->owner_go) {
                wake_go_subtree_on_activate(host, ch_tr->owner_go, depth + 1);
            }
        }
    }
}

void bridge_detail::disable_go_subtree_on_deactivate(proscenia_script_host_t* host, NativeAssetObject* go_nat,
                                      int depth) {
    if (!host || !go_nat || go_nat->is_prefab_template || depth > 16) return;
    const auto comps = go_nat->components;
    for (auto* comp : comps) {
        if (!comp || comp->class_id != 114 || comp->is_prefab_template) continue;
        if (comp->on_enable_called) {
            comp->on_enable_called = false;
            invoke_behaviour_sync_phase(host, comp, "OnDisable");
        }
    }
    if (go_nat->transform) {
        const auto children = go_nat->transform->children;
        for (auto* ch_tr : children) {
            if (ch_tr && ch_tr->owner_go && ch_tr->owner_go->active_self) {
                disable_go_subtree_on_deactivate(host, ch_tr->owner_go, depth + 1);
            }
        }
    }
}

void UnityObjectBridge::awaken_instantiated_behaviours(proscenia_script_host_t* host) {
    if (!host || !host->vtable || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    auto run_phase = [&](const char* method_name, int phase) {
        const size_t n = objects_.size();
        std::vector<NativeAssetObject*> order;
        order.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            auto* nat = objects_[i].get();
            if (!nat || nat->class_id != 114 || !nat->owner_go || nat->is_prefab_template ||
                nat->destroyed || nat->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            order.push_back(nat);
        }
        std::stable_sort(order.begin(), order.end(),
                         [](const NativeAssetObject* a, const NativeAssetObject* b) {
                             return a->execution_order < b->execution_order;
                         });
        for (auto* nat : order) {
            if (!nat->owner_go || !is_go_hierarchy_active(nat->owner_go)) continue;
            if (phase == 0) {
                if (!nat->awake_called) {
                    nat->awake_called = true;
                    invoke_behaviour_sync_phase(host, nat, "Awake");
                }
                // Match Unity's documented per-object Awake -> OnEnable pairing across
                // Script Execution Order so lower-order behaviours run OnEnable before
                // higher-order Awake() methods mutate their initialized state.
                if (nat->owner_go && is_go_hierarchy_active(nat->owner_go) && nat->enabled &&
                    !nat->on_enable_called) {
                    nat->on_enable_called = true;
                    invoke_behaviour_sync_phase(host, nat, "OnEnable");
                }
                continue;
            }
            if (phase == 2 && (!nat->enabled || nat->start_called)) continue;
            nat->start_called = true;

            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, nat->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
                obj == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
                cls == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, cls, method_name, 0u, &m) == PROSCENIA_SCRIPT_OK &&
                m != PROSCENIA_VM_HANDLE_NULL) {
                char err_buf[512] = {};
                proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
                proscenia_value_t start_ret{};
                if (host->vtable->invoke_method(host, m, obj, 0u, nullptr,
                                                phase == 2 ? &start_ret : nullptr,
                                                &err) != PROSCENIA_SCRIPT_OK) {
                    log_message(LogLevel::Warning,
                                std::string("Behaviour.") + method_name + " warning (" +
                                    nat->script_full_name + "): " + err_buf);
                } else if (phase == 2 && start_ret.kind == PROSCENIA_VAL_OBJECT &&
                           start_ret.as.obj != PROSCENIA_VM_HANDLE_NULL) {
                    // Per Unity MonoBehaviour.Start docs, Start() may return IEnumerator
                    // to run automatically as a coroutine on the behaviour.
                    proscenia_vm_class_t rcls = PROSCENIA_VM_HANDLE_NULL;
                    if (host->vtable->get_object_class(host, start_ret.as.obj, &rcls) ==
                            PROSCENIA_SCRIPT_OK &&
                        find_ienumerator_move_next(host, rcls) != PROSCENIA_VM_HANDLE_NULL) {
                        (void)start_coroutine_enumerator(host, nat, start_ret.as.obj, "Start",
                                                         nullptr);
                    }
                }
            }
        }
    };
    run_phase("Awake", 0);
    // Auto-start PlayOnAwake PlayableDirectors materialized in scenes (not only cloned prefabs)
    // and immediately evaluate frame 0 so initial defaults never flash before the first step.
    {
        const size_t pd_n = objects_.size();
        for (size_t i = 0; i < pd_n; ++i) {
            auto* pd = objects_[i].get();
            if (!pd || pd->class_id != 320 || pd->destroyed || pd->is_prefab_template) continue;
            if (!pd->enabled || !pd->pd_play_on_awake || pd->pd_state != 0 || pd->pd_done) continue;
            if (pd->owner_go && !is_go_hierarchy_active(pd->owner_go)) continue;
            pd->pd_state = 1;
            pd->pd_time = pd->pd_initial_time;
            pd->pd_prev_time = pd->pd_initial_time;
            pd->pd_evaluated_initial = true;
            if (pd->pd_duration <= 0.0) {
                pd->pd_duration = resolve_playable_director_duration(host, pd);
            }
            const auto b_it = pd_scene_bindings_.find(pd);
            const size_t b_cnt = (b_it != pd_scene_bindings_.end()) ? b_it->second.size() : 0u;
            log_message(LogLevel::Info,
                        "[PD] start " + (pd->owner_go ? pd->owner_go->name_utf8 : pd->name_utf8) +
                            " dur=" + std::to_string(pd->pd_duration) +
                            " bindings=" + std::to_string(b_cnt));
            evaluate_playable_director(host, pd, pd->pd_time);
        }
    }
    run_phase("Start", 2);
}

bool UnityObjectBridge::invoke_audio_pcm_reader(proscenia_script_host_t* host,
                                                const NativeAssetObject& clip,
                                                uint32_t frame_count,
                                                std::vector<float>& out_interleaved) const {
    out_interleaved.clear();
    if (!host || !host->vtable || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method || !host->vtable->create_float_array ||
        !host->vtable->get_array_data || !host->vtable->retain_handle) {
        return false;
    }
    if (!clip.audio_is_stream || clip.gc_handle == PROSCENIA_VM_HANDLE_NULL ||
        clip.audio_channels <= 0 || frame_count == 0u) {
        return false;
    }
    proscenia_vm_object_t clip_obj = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, clip.gc_handle, &clip_obj) != PROSCENIA_SCRIPT_OK ||
        clip_obj == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->get_object_class(host, clip_obj, &cls) != PROSCENIA_SCRIPT_OK ||
        cls == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    proscenia_vm_method_t m_invoke = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->find_method(host, cls, "InvokePCMReaderCallback_Internal", 1u, &m_invoke) !=
            PROSCENIA_SCRIPT_OK ||
        m_invoke == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }

    const uint32_t total_floats = frame_count * static_cast<uint32_t>(clip.audio_channels);
    proscenia_vm_object_t arr_obj = PROSCENIA_VM_HANDLE_NULL;
    if (clip.audio_pcm_buf_gc != PROSCENIA_VM_HANDLE_NULL && clip.audio_pcm_buf_len == total_floats) {
        if (host->vtable->resolve_handle(host, clip.audio_pcm_buf_gc, &arr_obj) !=
            PROSCENIA_SCRIPT_OK) {
            arr_obj = PROSCENIA_VM_HANDLE_NULL;
        }
    }
    if (arr_obj == PROSCENIA_VM_HANDLE_NULL) {
        if (clip.audio_pcm_buf_gc != PROSCENIA_VM_HANDLE_NULL && host->vtable->release_handle) {
            host->vtable->release_handle(host, clip.audio_pcm_buf_gc);
            clip.audio_pcm_buf_gc = PROSCENIA_VM_HANDLE_NULL;
            clip.audio_pcm_buf_len = 0;
        }
        char err_buf[256] = {};
        proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
        if (host->vtable->create_float_array(host, total_floats, &arr_obj, &err) !=
                PROSCENIA_SCRIPT_OK ||
            arr_obj == PROSCENIA_VM_HANDLE_NULL) {
            return false;
        }
        proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->retain_handle(host, arr_obj, 0, &gh) == PROSCENIA_SCRIPT_OK &&
            gh != PROSCENIA_VM_HANDLE_NULL) {
            clip.audio_pcm_buf_gc = gh;
            clip.audio_pcm_buf_len = total_floats;
        }
    }

    proscenia_value_t arg{};
    arg.kind = PROSCENIA_VAL_OBJECT;
    arg.as.obj = arr_obj;
    char err_buf[512] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    if (host->vtable->invoke_method(host, m_invoke, clip_obj, 1u, &arg, nullptr, &err) !=
        PROSCENIA_SCRIPT_OK) {
        return false;
    }

    const void* raw_ptr = nullptr;
    size_t arr_len = 0;
    size_t elem_sz = 0;
    if (host->vtable->get_array_data(host, arr_obj, &raw_ptr, &arr_len, &elem_sz) !=
            PROSCENIA_SCRIPT_OK ||
        !raw_ptr || elem_sz != sizeof(float) || arr_len == 0) {
        return false;
    }
    const auto* src = static_cast<const float*>(raw_ptr);
    out_interleaved.assign(src, src + arr_len);
    return true;
}

void UnityObjectBridge::invoke_application_quit(proscenia_script_host_t* host) {
    if (!host || !host->vtable || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    const size_t n = objects_.size();
    std::vector<NativeAssetObject*> order;
    order.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        auto* nat = objects_[i].get();
        if (!nat || nat->class_id != 114 || nat->is_prefab_template ||
            nat->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
            continue;
        }
        order.push_back(nat);
    }
    std::stable_sort(order.begin(), order.end(),
                     [](const NativeAssetObject* a, const NativeAssetObject* b) {
                         return a->execution_order < b->execution_order;
                     });
    for (auto* nat : order) {
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, nat->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
            obj == PROSCENIA_VM_HANDLE_NULL) {
            continue;
        }
        proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
            cls == PROSCENIA_VM_HANDLE_NULL) {
            continue;
        }
        proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, cls, "OnApplicationQuit", 0u, &m) == PROSCENIA_SCRIPT_OK &&
            m != PROSCENIA_VM_HANDLE_NULL) {
            char err_buf[512] = {};
            proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
            if (host->vtable->invoke_method(host, m, obj, 0u, nullptr, nullptr, &err) !=
                PROSCENIA_SCRIPT_OK) {
                log_message(LogLevel::Warning,
                            "Behaviour.OnApplicationQuit warning (" + nat->script_full_name +
                                "): " + err_buf);
            }
        }
    }
}

void UnityObjectBridge::release_coroutine_handles(proscenia_script_host_t* host,
                                                    ActiveCoroutine& co) {
    if (!host || !host->vtable || !host->vtable->release_handle) {
        co.coroutine_gc = PROSCENIA_VM_HANDLE_NULL;
        co.waiting_co_gc = PROSCENIA_VM_HANDLE_NULL;
        co.waiting_async_gc = PROSCENIA_VM_HANDLE_NULL;
        co.stack.clear();
        return;
    }
    if (co.coroutine_gc != PROSCENIA_VM_HANDLE_NULL) {
        host->vtable->release_handle(host, co.coroutine_gc);
        co.coroutine_gc = PROSCENIA_VM_HANDLE_NULL;
    }
    if (co.waiting_co_gc != PROSCENIA_VM_HANDLE_NULL) {
        host->vtable->release_handle(host, co.waiting_co_gc);
        co.waiting_co_gc = PROSCENIA_VM_HANDLE_NULL;
    }
    if (co.waiting_async_gc != PROSCENIA_VM_HANDLE_NULL) {
        host->vtable->release_handle(host, co.waiting_async_gc);
        co.waiting_async_gc = PROSCENIA_VM_HANDLE_NULL;
    }
    for (auto gh : co.stack) {
        if (gh != PROSCENIA_VM_HANDLE_NULL) {
            host->vtable->release_handle(host, gh);
        }
    }
    co.stack.clear();
}

void UnityObjectBridge::inspect_coroutine_yield(proscenia_script_host_t* host, size_t co_index,
                                                proscenia_vm_object_t enum_obj,
                                                proscenia_vm_class_t enum_cls, int depth) {
    if (!host || !host->vtable || depth > 8 || co_index >= coroutines_.size() ||
        coroutines_[co_index].cancelled || !host->vtable->find_method ||
        !host->vtable->invoke_method || !host->vtable->get_object_class ||
        !host->vtable->retain_handle) {
        return;
    }
    proscenia_vm_method_t m_cur = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->find_method(host, enum_cls, "System.Collections.IEnumerator.get_Current", 0u,
                                  &m_cur) != PROSCENIA_SCRIPT_OK ||
        m_cur == PROSCENIA_VM_HANDLE_NULL) {
        if (host->vtable->find_method(host, enum_cls, "get_Current", 0u, &m_cur) !=
                PROSCENIA_SCRIPT_OK ||
            m_cur == PROSCENIA_VM_HANDLE_NULL) {
            return;
        }
    }
    char ebuf[256] = {};
    proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
    proscenia_value_t cv{};
    if (host->vtable->invoke_method(host, m_cur, enum_obj, 0u, nullptr, &cv, &eb) !=
            PROSCENIA_SCRIPT_OK ||
        cv.kind != PROSCENIA_VAL_OBJECT || cv.as.obj == PROSCENIA_VM_HANDLE_NULL) {
        return;
    }
    proscenia_vm_class_t ccls = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->get_object_class(host, cv.as.obj, &ccls) != PROSCENIA_SCRIPT_OK ||
        ccls == PROSCENIA_VM_HANDLE_NULL) {
        return;
    }
    const proscenia_vm_class_t cls_wfs =
        resolve_class(host, "UnityEngine.CoreModule", "UnityEngine", "WaitForSeconds");
    if (cls_wfs != PROSCENIA_VM_HANDLE_NULL && ccls == cls_wfs && host->vtable->get_field_bytes) {
        float secs = 0.0f;
        size_t got = 0;
        if (host->vtable->get_field_bytes(host, cv.as.obj, "m_Seconds", &secs, sizeof(secs),
                                          &got) == PROSCENIA_SCRIPT_OK &&
            got == sizeof(float) && secs > 0.0f) {
            coroutines_[co_index].wait_timer = secs;
        }
        return;
    }
    const proscenia_vm_class_t cls_co =
        resolve_class(host, "UnityEngine.CoreModule", "UnityEngine", "Coroutine");
    if (cls_co != PROSCENIA_VM_HANDLE_NULL && ccls == cls_co) {
        // Wait only if the target coroutine is still alive.
        bool target_alive = false;
        if (host->vtable->resolve_handle) {
            for (size_t j = 0; j < coroutines_.size(); ++j) {
                if (coroutines_[j].cancelled || coroutines_[j].coroutine_gc == PROSCENIA_VM_HANDLE_NULL)
                    continue;
                proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->resolve_handle(host, coroutines_[j].coroutine_gc, &resolved) ==
                        PROSCENIA_SCRIPT_OK &&
                    resolved == cv.as.obj) {
                    target_alive = true;
                    break;
                }
            }
        }
        if (target_alive) {
            proscenia_vm_gc_handle_t wgh = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->retain_handle(host, cv.as.obj, 0, &wgh) == PROSCENIA_SCRIPT_OK &&
                wgh != PROSCENIA_VM_HANDLE_NULL) {
                coroutines_[co_index].waiting_co_gc = wgh;
            }
        }
        return;
    }
    proscenia_vm_method_t m_mn = find_ienumerator_move_next(host, ccls);
    if (m_mn == PROSCENIA_VM_HANDLE_NULL) {
        // Check AsyncOperation (not an IEnumerator, polls get_isDone).
        proscenia_vm_method_t m_done = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, ccls, "get_isDone", 0u, &m_done) == PROSCENIA_SCRIPT_OK &&
            m_done != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_gc_handle_t agh = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->retain_handle(host, cv.as.obj, 0, &agh) != PROSCENIA_SCRIPT_OK) {
                agh = PROSCENIA_VM_HANDLE_NULL;
            }
            proscenia_value_t drv{};
            const auto dst =
                host->vtable->invoke_method(host, m_done, cv.as.obj, 0u, nullptr, &drv, &eb);
            if (co_index >= coroutines_.size() || coroutines_[co_index].cancelled) {
                if (agh != PROSCENIA_VM_HANDLE_NULL && host->vtable->release_handle) {
                    host->vtable->release_handle(host, agh);
                }
                return;
            }
            if (dst == PROSCENIA_SCRIPT_OK && drv.as.b == 0 && agh != PROSCENIA_VM_HANDLE_NULL) {
                coroutines_[co_index].waiting_async_gc = agh;
            } else if (agh != PROSCENIA_VM_HANDLE_NULL && host->vtable->release_handle) {
                host->vtable->release_handle(host, agh);
            }
        }
        return;
    }
    // Nested IEnumerator or CustomYieldInstruction (WaitUntil/WaitWhile/WaitForSecondsRealtime).
    if (coroutines_[co_index].stack.size() >= 16u) {
        return;
    }
    proscenia_vm_gc_handle_t sub_gh = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->retain_handle(host, cv.as.obj, 0, &sub_gh) != PROSCENIA_SCRIPT_OK ||
        sub_gh == PROSCENIA_VM_HANDLE_NULL) {
        return;
    }
    coroutines_[co_index].stack.push_back(sub_gh);
    proscenia_vm_method_t m_kw = PROSCENIA_VM_HANDLE_NULL;
    const bool is_custom_yield =
        (host->vtable->find_method(host, ccls, "get_keepWaiting", 0u, &m_kw) == PROSCENIA_SCRIPT_OK &&
         m_kw != PROSCENIA_VM_HANDLE_NULL);
    // Regular nested IEnumerator starts stepping immediately (matches Unity StartCoroutine docs).
    if (!is_custom_yield) {
        proscenia_value_t srv{};
        ebuf[0] = '\0';
        const auto sst = host->vtable->invoke_method(host, m_mn, cv.as.obj, 0u, nullptr, &srv, &eb);
        if (co_index >= coroutines_.size() || coroutines_[co_index].cancelled) {
            return;
        }
        if (sst != PROSCENIA_SCRIPT_OK) {
            log_message(LogLevel::Warning,
                        std::string("Nested coroutine MoveNext warning: ") + ebuf);
            if (!coroutines_[co_index].stack.empty()) {
                const auto popped = coroutines_[co_index].stack.back();
                coroutines_[co_index].stack.pop_back();
                if (host->vtable->release_handle && popped != PROSCENIA_VM_HANDLE_NULL) {
                    host->vtable->release_handle(host, popped);
                }
            }
        } else if (srv.as.b == 0) {
            if (!coroutines_[co_index].stack.empty()) {
                const auto popped = coroutines_[co_index].stack.back();
                coroutines_[co_index].stack.pop_back();
                if (host->vtable->release_handle && popped != PROSCENIA_VM_HANDLE_NULL) {
                    host->vtable->release_handle(host, popped);
                }
            }
        } else {
            inspect_coroutine_yield(host, co_index, cv.as.obj, ccls, depth + 1);
        }
    }
}

proscenia_vm_object_t UnityObjectBridge::start_coroutine_enumerator(
    proscenia_script_host_t* host, NativeAssetObject* owner, proscenia_vm_object_t enum_obj,
    const std::string& method_name, proscenia_error_buf_t* out_err) {
    if (!host || !host->vtable || enum_obj == PROSCENIA_VM_HANDLE_NULL) {
        return PROSCENIA_VM_HANDLE_NULL;
    }
    // Allocate UnityEngine.Coroutine handle first.
    proscenia_vm_object_t co_obj = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->create_object) {
        const auto cls_co =
            resolve_class(host, "UnityEngine.CoreModule", "UnityEngine", "Coroutine");
        if (cls_co != PROSCENIA_VM_HANDLE_NULL) {
            (void)host->vtable->create_object(host, cls_co, &co_obj, out_err);
        }
    }
    // Pin coroutine and enumerator across MoveNext() so GC cannot sweep them mid-step.
    proscenia_vm_gc_handle_t co_gc = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_gc_handle_t en_gc = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->retain_handle) {
        if (co_obj != PROSCENIA_VM_HANDLE_NULL) {
            (void)host->vtable->retain_handle(host, co_obj, 0, &co_gc);
        }
        (void)host->vtable->retain_handle(host, enum_obj, 0, &en_gc);
    }
    // Step MoveNext() synchronously once (matches standard Unity StartCoroutine semantics).
    bool keep_running = false;
    proscenia_vm_class_t ecls = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->get_object_class && host->vtable->find_method &&
        host->vtable->invoke_method) {
        proscenia_vm_method_t m_next = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->get_object_class(host, enum_obj, &ecls) == PROSCENIA_SCRIPT_OK &&
            (m_next = find_ienumerator_move_next(host, ecls)) != PROSCENIA_VM_HANDLE_NULL) {
            char ebuf[256] = {};
            proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
            proscenia_value_t rv{};
            const auto st =
                host->vtable->invoke_method(host, m_next, enum_obj, 0u, nullptr, &rv, &eb);
            if (st == PROSCENIA_SCRIPT_OK) {
                keep_running = (rv.as.b != 0);
            } else {
                log_message(LogLevel::Warning,
                            std::string("StartCoroutine.MoveNext warning: ") + ebuf);
            }
        }
    }
    if (keep_running && en_gc != PROSCENIA_VM_HANDLE_NULL) {
        ActiveCoroutine entry{};
        entry.owner = owner;
        entry.method_name = method_name;
        entry.coroutine_gc = co_gc;
        entry.stack.push_back(en_gc);
        const size_t new_idx = coroutines_.size();
        coroutines_.push_back(std::move(entry));
        if (ecls != PROSCENIA_VM_HANDLE_NULL) {
            inspect_coroutine_yield(host, new_idx, enum_obj, ecls, 0);
        }
    } else if (host->vtable->release_handle) {
        if (co_gc != PROSCENIA_VM_HANDLE_NULL) host->vtable->release_handle(host, co_gc);
        if (en_gc != PROSCENIA_VM_HANDLE_NULL) host->vtable->release_handle(host, en_gc);
    }
    return co_obj;
}

void UnityObjectBridge::tick_coroutines(proscenia_script_host_t* host, float delta_seconds) {
    if (delta_seconds > 0.0f && delta_seconds < 0.25f) {
        last_delta_time_ = delta_seconds;
    }
    step_audio_sources(delta_seconds);
    if (!host || !host->vtable || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    if (coroutines_.empty()) {
        flush_pending_destroys(host, delta_seconds);
        return;
    }
    const size_t n = coroutines_.size();
    for (size_t i = 0; i < n; ++i) {
        if (coroutines_[i].cancelled || coroutines_[i].stack.empty()) {
            coroutines_[i].cancelled = true;
            continue;
        }
        if (coroutines_[i].owner && coroutines_[i].owner->owner_go &&
            !is_go_hierarchy_active(coroutines_[i].owner->owner_go)) {
            continue;
        }
        if (coroutines_[i].wait_timer > 0.0f) {
            coroutines_[i].wait_timer -= (delta_seconds > 0.0f ? delta_seconds : 0.0f);
            if (coroutines_[i].wait_timer > 0.0f) continue;
            coroutines_[i].wait_timer = 0.0f;
        }
        if (coroutines_[i].waiting_co_gc != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t target_obj = PROSCENIA_VM_HANDLE_NULL;
            bool still_alive = false;
            if (host->vtable->resolve_handle(host, coroutines_[i].waiting_co_gc, &target_obj) ==
                    PROSCENIA_SCRIPT_OK &&
                target_obj != PROSCENIA_VM_HANDLE_NULL) {
                for (size_t j = 0; j < coroutines_.size(); ++j) {
                    if (coroutines_[j].cancelled ||
                        coroutines_[j].coroutine_gc == PROSCENIA_VM_HANDLE_NULL) {
                        continue;
                    }
                    proscenia_vm_object_t other = PROSCENIA_VM_HANDLE_NULL;
                    if (host->vtable->resolve_handle(host, coroutines_[j].coroutine_gc, &other) ==
                            PROSCENIA_SCRIPT_OK &&
                        other == target_obj) {
                        still_alive = true;
                        break;
                    }
                }
            }
            if (still_alive) continue;
            if (host->vtable->release_handle) {
                host->vtable->release_handle(host, coroutines_[i].waiting_co_gc);
            }
            coroutines_[i].waiting_co_gc = PROSCENIA_VM_HANDLE_NULL;
        }
        if (coroutines_[i].waiting_async_gc != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t op_obj = PROSCENIA_VM_HANDLE_NULL;
            bool done = true;
            if (host->vtable->resolve_handle(host, coroutines_[i].waiting_async_gc, &op_obj) ==
                    PROSCENIA_SCRIPT_OK &&
                op_obj != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_class_t ocls = PROSCENIA_VM_HANDLE_NULL;
                proscenia_vm_method_t m_done = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->get_object_class(host, op_obj, &ocls) == PROSCENIA_SCRIPT_OK &&
                    host->vtable->find_method(host, ocls, "get_isDone", 0u, &m_done) ==
                        PROSCENIA_SCRIPT_OK &&
                    m_done != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_value_t drv{};
                    char ebuf[128] = {};
                    proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
                    if (host->vtable->invoke_method(host, m_done, op_obj, 0u, nullptr, &drv, &eb) ==
                            PROSCENIA_SCRIPT_OK &&
                        drv.as.b == 0) {
                        done = false;
                    }
                }
            }
            if (!done) continue;
            if (host->vtable->release_handle) {
                host->vtable->release_handle(host, coroutines_[i].waiting_async_gc);
            }
            coroutines_[i].waiting_async_gc = PROSCENIA_VM_HANDLE_NULL;
        }

        // Step the top of wait_stack; if a nested IEnumerator/CustomYieldInstruction completes,
        // pop it and immediately resume its parent in the same frame.
        int unwind_guard = 0;
        while (!coroutines_[i].cancelled && !coroutines_[i].stack.empty() && unwind_guard++ < 16) {
            const proscenia_vm_gc_handle_t top_gh = coroutines_[i].stack.back();
            proscenia_vm_object_t enum_obj = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, top_gh, &enum_obj) != PROSCENIA_SCRIPT_OK ||
                enum_obj == PROSCENIA_VM_HANDLE_NULL) {
                coroutines_[i].stack.pop_back();
                if (host->vtable->release_handle && top_gh != PROSCENIA_VM_HANDLE_NULL) {
                    host->vtable->release_handle(host, top_gh);
                }
                continue;
            }
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_method_t m_next = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->get_object_class(host, enum_obj, &cls) != PROSCENIA_SCRIPT_OK ||
                (m_next = find_ienumerator_move_next(host, cls)) == PROSCENIA_VM_HANDLE_NULL) {
                coroutines_[i].stack.pop_back();
                if (host->vtable->release_handle && top_gh != PROSCENIA_VM_HANDLE_NULL) {
                    host->vtable->release_handle(host, top_gh);
                }
                continue;
            }
            const bool is_root = (coroutines_[i].stack.size() == 1u);
            char ebuf[256] = {};
            proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
            proscenia_value_t rv{};
            const auto st =
                host->vtable->invoke_method(host, m_next, enum_obj, 0u, nullptr, &rv, &eb);
            if (i >= coroutines_.size()) {
                break;
            }
            if (st != PROSCENIA_SCRIPT_OK) {
                log_message(LogLevel::Warning,
                            std::string("Coroutine.MoveNext warning: ") + ebuf);
                coroutines_[i].cancelled = true;
                break;
            }
            if (rv.as.b == 0) {
                if (!coroutines_[i].stack.empty()) {
                    const auto popped = coroutines_[i].stack.back();
                    coroutines_[i].stack.pop_back();
                    if (host->vtable->release_handle && popped != PROSCENIA_VM_HANDLE_NULL) {
                        host->vtable->release_handle(host, popped);
                    }
                }
                if (is_root || coroutines_[i].stack.empty()) {
                    coroutines_[i].cancelled = true;
                    break;
                }
                // Parent resumes right away on the same frame.
                continue;
            }
            // If this is a CustomYieldInstruction, leave it on the stack without inspecting Current.
            proscenia_vm_method_t m_kw = PROSCENIA_VM_HANDLE_NULL;
            if (!is_root &&
                host->vtable->find_method(host, cls, "get_keepWaiting", 0u, &m_kw) ==
                    PROSCENIA_SCRIPT_OK &&
                m_kw != PROSCENIA_VM_HANDLE_NULL) {
                break;
            }
            inspect_coroutine_yield(host, i, enum_obj, cls, 0);
            break;
        }
    }
    size_t write = 0;
    for (size_t read = 0; read < coroutines_.size(); ++read) {
        if (coroutines_[read].cancelled) {
            release_coroutine_handles(host, coroutines_[read]);
        } else {
            if (write != read) coroutines_[write] = std::move(coroutines_[read]);
            ++write;
        }
    }
    coroutines_.resize(write);
    flush_pending_destroys(host, delta_seconds);
}

void UnityObjectBridge::destroy_native_object(proscenia_script_host_t* host,
                                              NativeAssetObject* nat) {
    if (!nat || nat->destroyed || nat->is_prefab_template) {
        return;
    }
    nat->destroyed = true;
    auto finalize_cleanup = [&](NativeAssetObject* target) {
        if (!target) return;
        if (active_rt_ptr_ == target) {
            active_rt_ptr_ = nullptr;
        }
        if (target->class_id == 82 && target->audio_playing) {
            target->audio_playing = false;
            target->audio_paused = false;
            if (audio_stop_cb_) {
                audio_stop_cb_(*target);
            }
        }
        if ((target->class_id == 28 || target->class_id == 84 || target->class_id == 21) &&
            texture_destroyed_cb_) {
            texture_destroyed_cb_(*target);
        }
        // Clear m_CachedPtr on the managed wrapper before releasing its GC handle so
        // UnityEngine.Object.operator bool sees null immediately and GC can reclaim it.
        if (host && host->vtable && target->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
            host->vtable->resolve_handle && host->vtable->set_field_ptr) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, target->gc_handle, &obj) ==
                    PROSCENIA_SCRIPT_OK &&
                obj != PROSCENIA_VM_HANDLE_NULL) {
                (void)host->vtable->set_field_ptr(host, obj, "m_CachedPtr", nullptr);
            }
        }
        if (host && host->vtable && host->vtable->release_handle) {
            if (target->audio_pcm_buf_gc != PROSCENIA_VM_HANDLE_NULL) {
                host->vtable->release_handle(host, target->audio_pcm_buf_gc);
            }
            if (target->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                host->vtable->release_handle(host, target->gc_handle);
            }
            if (auto rit = ab_request_assets_.find(target); rit != ab_request_assets_.end()) {
                for (auto gh : rit->second) {
                    if (gh != PROSCENIA_VM_HANDLE_NULL) {
                        host->vtable->release_handle(host, gh);
                    }
                }
                ab_request_assets_.erase(rit);
            }
        } else {
            ab_request_assets_.erase(target);
        }
        target->audio_pcm_buf_gc = PROSCENIA_VM_HANDLE_NULL;
        target->audio_pcm_buf_len = 0u;
        target->gc_handle = PROSCENIA_VM_HANDLE_NULL;

        if (!target->file_key.empty() && target->path_id != 0) {
            const std::string akey = target->file_key + "#" + std::to_string(target->path_id);
            if (auto ait = by_asset_key_.find(akey);
                ait != by_asset_key_.end() && ait->second == target) {
                by_asset_key_.erase(ait);
            }
        }
        for (auto it = by_resource_key_.begin(); it != by_resource_key_.end();) {
            if (it->second == target) {
                it = by_resource_key_.erase(it);
            } else {
                ++it;
            }
        }
        temp_rt_pool_.erase(
            std::remove_if(temp_rt_pool_.begin(), temp_rt_pool_.end(),
                           [target](const TempRtPoolEntry& e) { return e.nat == target; }),
            temp_rt_pool_.end());
        pending_video_events_.erase(
            std::remove_if(pending_video_events_.begin(), pending_video_events_.end(),
                           [target](const PendingVideoEvent& ev) { return ev.native == target; }),
            pending_video_events_.end());
        if (target->class_id == 328) {
            release_video_player_runtime(target);
        }

        std::vector<uint8_t>().swap(target->runtime_rgba);
        std::vector<uint8_t>().swap(target->text_bytes);
        std::vector<NativeAssetObject*>().swap(target->renderer_materials);
        std::string().swap(target->ui_text);

        meshes_.erase(target);
        material_textures_.erase(target);
        material_tex_offsets_.erase(target);
        material_tex_scales_.erase(target);
        material_floats_.erase(target);
        material_colors_.erase(target);
        material_ints_.erase(target);
        renderer_mpbs_.erase(target);
        anim_clips_.erase(target);
        anim_controllers_.erase(target);
        animators_.erase(target);
        pd_scene_bindings_.erase(target);
        pd_exposed_references_.erase(target);
        timeline_assets_.erase(target);
        timeline_tracks_.erase(target);
        anim_playable_assets_.erase(target);
        control_playable_assets_.erase(target);
        audio_playable_assets_.erase(target);
        audio_mixers_.erase(target);
        pd_runtime_.erase(target);
        clip_pcm_samples_.erase(target);
        asset_bundle_manifests_.erase(target);
        erase_rt_descriptor(this, target);
        erase_2d_core_object(this, target);
        erase_2d_vfx_object(this, target);
    };
    if (nat->class_id == 1) {
        // Per Unity Object.Destroy / MonoBehaviour lifecycle documentation, OnDisable and
        // OnDestroy execute across the hierarchy BEFORE sibling components or GameObjects lose
        // their native backing (m_CachedPtr) or component lists.
        // Note: nat->destroyed was already set at entry to prevent re-entrant destruction,
        // so allow go == nat during subtree collection and final cleanup.
        std::vector<NativeAssetObject*> gos;
        std::vector<NativeAssetObject*> comps;
        std::unordered_set<NativeAssetObject*> seen_gos;
        auto collect_subtree = [&](auto&& fn, NativeAssetObject* go, int depth) -> void {
            if (!go || (go != nat && go->destroyed) || depth > 32 || !seen_gos.insert(go).second) {
                return;
            }
            gos.push_back(go);
            for (auto* comp : go->components) {
                if (comp && !comp->destroyed) comps.push_back(comp);
            }
            if (go->transform) {
                for (auto* ch_tr : go->transform->children) {
                    if (ch_tr && ch_tr->owner_go) fn(fn, ch_tr->owner_go, depth + 1);
                }
            }
        };
        collect_subtree(collect_subtree, nat, 0);

        for (auto* comp : comps) {
            if (!comp || comp->destroyed || comp->class_id != 114) continue;
            if (comp->on_enable_called) {
                comp->on_enable_called = false;
                invoke_behaviour_sync_phase(host, comp, "OnDisable");
            }
        }
        for (auto* comp : comps) {
            if (!comp || comp->destroyed || comp->class_id != 114) continue;
            invoke_behaviour_sync_phase(host, comp, "OnDestroy");
            for (auto& co : coroutines_) {
                if (co.owner == comp) co.cancelled = true;
            }
        }

        if (nat->transform && nat->transform->parent) {
            auto& siblings = nat->transform->parent->children;
            siblings.erase(std::remove(siblings.begin(), siblings.end(), nat->transform),
                           siblings.end());
            nat->transform->parent = nullptr;
        }
        for (auto* go : gos) {
            if (!go) continue;
            go->active_self = false;
            if (go->transform) {
                go->transform->children.clear();
                go->transform->parent = nullptr;
            }
            go->components.clear();
        }
        for (auto* comp : comps) {
            if (!comp || comp->destroyed) continue;
            comp->destroyed = true;
            comp->enabled = false;
            comp->owner_go = nullptr;
            finalize_cleanup(comp);
        }
        for (auto* go : gos) {
            if (!go || (go != nat && go->destroyed)) continue;
            go->destroyed = true;
            finalize_cleanup(go);
        }
        return;
    }
    if (nat->class_id == 114) {
        if (nat->on_enable_called) {
            nat->on_enable_called = false;
            invoke_behaviour_sync_phase(host, nat, "OnDisable");
        }
        invoke_behaviour_sync_phase(host, nat, "OnDestroy");
        for (auto& co : coroutines_) {
            if (co.owner == nat) co.cancelled = true;
        }
    }
    nat->enabled = false;
    if (nat->owner_go) {
        auto& comps = nat->owner_go->components;
        comps.erase(std::remove(comps.begin(), comps.end(), nat), comps.end());
        nat->owner_go = nullptr;
    }
    finalize_cleanup(nat);
}

void UnityObjectBridge::unload_asset_bundle(proscenia_script_host_t* host,
                                            NativeAssetObject* ab_nat, bool unload_all) {
    if (!ab_nat) return;
    std::string file_key;
    if (auto it = asset_bundles_.find(ab_nat); it != asset_bundles_.end()) {
        if (it->second) {
            file_key = it->second->sf_ptr ? it->second->sf_ptr->key : it->second->sf_owner.key;
            if (host && host->vtable && host->vtable->release_handle) {
                for (auto& [pid, gh] : it->second->cached_assets) {
                    (void)pid;
                    if (gh != PROSCENIA_VM_HANDLE_NULL) {
                        host->vtable->release_handle(host, gh);
                    }
                }
            }
            it->second->cached_assets.clear();
        }
        asset_bundles_.erase(it);
    }
    bool still_referenced = false;
    if (!file_key.empty()) {
        for (const auto& [other_nat, other_ab] : asset_bundles_) {
            (void)other_nat;
            if (!other_ab) continue;
            const std::string& other_key =
                other_ab->sf_ptr ? other_ab->sf_ptr->key : other_ab->sf_owner.key;
            if (other_key == file_key) {
                still_referenced = true;
                break;
            }
        }
    }
    if (!file_key.empty() && !still_referenced) {
        if (unload_all) {
            const std::string prefix = file_key + "#";
            std::vector<NativeAssetObject*> to_unload;
            for (auto it = by_asset_key_.begin(); it != by_asset_key_.end();) {
                if (it->first.starts_with(prefix)) {
                    if (it->second) to_unload.push_back(it->second);
                    it = by_asset_key_.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto* asset : to_unload) {
                if (!asset || asset->destroyed) continue;
                asset->is_prefab_template = false;
                destroy_native_object(host, asset);
            }
        }
        if (bundle_unloaded_cb_) {
            bundle_unloaded_cb_(file_key, unload_all);
        }
        if (unload_all) {
            release_allocator_memory();
        }
    }
    ab_nat->is_prefab_template = false;
    destroy_native_object(host, ab_nat);
}

void UnityObjectBridge::flush_pending_destroys(proscenia_script_host_t* host, float delta_seconds) {
    if (pending_destroys_.empty()) return;
    const float step = (delta_seconds > 0.0f) ? delta_seconds : 0.0f;
    std::vector<PendingDestroy> batch;
    batch.swap(pending_destroys_);
    std::vector<PendingDestroy> remaining;
    for (auto& item : batch) {
        if (!item.native || item.native->destroyed) continue;
        if (item.remaining > 0.0f) {
            item.remaining -= step;
            if (item.remaining > 0.0f) {
                remaining.push_back(item);
                continue;
            }
        }
        destroy_native_object(host, item.native);
    }
    if (!remaining.empty()) {
        pending_destroys_.insert(pending_destroys_.end(), remaining.begin(), remaining.end());
    }
}

void UnityObjectBridge::notify_canvas_group_changed(proscenia_script_host_t* host,
                                                    NativeAssetObject* root_go) {
    if (!host || !host->vtable || !root_go || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    std::unordered_set<NativeAssetObject*> visited;
    auto dfs = [&](auto&& fn, NativeAssetObject* go, int depth) -> void {
        if (!go || depth > 24 || !visited.insert(go).second) return;
        for (auto* c : go->components) {
            if (!c || c->class_id != 114 || c->is_prefab_template ||
                c->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, c->gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
                obj != PROSCENIA_VM_HANDLE_NULL &&
                host->vtable->get_object_class(host, obj, &cls) == PROSCENIA_SCRIPT_OK &&
                host->vtable->find_method(host, cls, "OnCanvasGroupChanged", 0u, &m) ==
                    PROSCENIA_SCRIPT_OK &&
                m != PROSCENIA_VM_HANDLE_NULL) {
                char ebuf[128] = {};
                proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
                (void)host->vtable->invoke_method(host, m, obj, 0u, nullptr, nullptr, &eb);
            }
        }
        if (go->transform) {
            for (auto* ch : go->transform->children) {
                if (ch && ch->owner_go) fn(fn, ch->owner_go, depth + 1);
            }
        }
    };
    dfs(dfs, root_go, 0);
}

void UnityObjectBridge::notify_rect_transform_dimensions_changed(proscenia_script_host_t* host,
                                                                 NativeAssetObject* root_go) {
    if (!host || !host->vtable || !root_go || root_go->is_prefab_template ||
        !root_go->active_self || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    auto dfs = [&](auto&& fn, NativeAssetObject* go, int depth) -> void {
        if (!go || !go->active_self || go->is_prefab_template || depth > 16) return;
        if (!rect_dim_notify_active_.insert(go).second) return;
        const auto comps_snap = go->components;
        for (auto* c : comps_snap) {
            if (!c || c->class_id != 114 || !c->enabled || c->is_prefab_template ||
                c->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, c->gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
                obj != PROSCENIA_VM_HANDLE_NULL &&
                host->vtable->get_object_class(host, obj, &cls) == PROSCENIA_SCRIPT_OK &&
                host->vtable->find_method(host, cls, "OnRectTransformDimensionsChange", 0u, &m) ==
                    PROSCENIA_SCRIPT_OK &&
                m != PROSCENIA_VM_HANDLE_NULL) {
                char ebuf[128] = {};
                proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
                (void)host->vtable->invoke_method(host, m, obj, 0u, nullptr, nullptr, &eb);
            }
        }
        if (go->transform) {
            const auto ch_snap = go->transform->children;
            for (auto* ch : ch_snap) {
                if (!ch || ch->class_id != 224 || !ch->owner_go) continue;
                const bool stretched = (std::fabs(ch->anchor_max.x - ch->anchor_min.x) > 1e-4f ||
                                        std::fabs(ch->anchor_max.y - ch->anchor_min.y) > 1e-4f);
                if (stretched) fn(fn, ch->owner_go, depth + 1);
            }
        }
        rect_dim_notify_active_.erase(go);
    };
    dfs(dfs, root_go, 0);
}

void UnityObjectBridge::notify_canvas_hierarchy_changed(proscenia_script_host_t* host,
                                                        NativeAssetObject* root_go) {
    if (!host || !host->vtable || !root_go || root_go->is_prefab_template ||
        !root_go->active_self || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    struct ScopeErase {
        std::unordered_set<NativeAssetObject*>& set;
        NativeAssetObject* key;
        ~ScopeErase() { set.erase(key); }
    };
    auto dfs = [&](auto&& fn, NativeAssetObject* go, int depth) -> void {
        if (!go || !go->active_self || go->is_prefab_template || depth > 24) return;
        if (!canvas_hier_notify_active_.insert(go).second) return;
        ScopeErase guard{canvas_hier_notify_active_, go};
        // Do not skip GOs with disabled Canvas: Unity delivers OnCanvasHierarchyChanged across
        // the active subtree so child Graphics re-evaluate GetComponentsInParent<Canvas>(false).
        const auto comps_snap = go->components;
        for (auto* c : comps_snap) {
            if (!c || c->class_id != 114 || !c->enabled || c->destroyed ||
                c->is_prefab_template || c->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, c->gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
                obj != PROSCENIA_VM_HANDLE_NULL &&
                host->vtable->get_object_class(host, obj, &cls) == PROSCENIA_SCRIPT_OK &&
                host->vtable->find_method(host, cls, "OnCanvasHierarchyChanged", 0u, &m) ==
                    PROSCENIA_SCRIPT_OK &&
                m != PROSCENIA_VM_HANDLE_NULL) {
                char ebuf[128] = {};
                proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
                (void)host->vtable->invoke_method(host, m, obj, 0u, nullptr, nullptr, &eb);
            }
        }
        if (go->transform) {
            const auto ch_snap = go->transform->children;
            for (auto* ch : ch_snap) {
                if (ch && ch->owner_go) fn(fn, ch->owner_go, depth + 1);
            }
        }
    };
    dfs(dfs, root_go, 0);
}

void UnityObjectBridge::notify_transform_parent_changed(proscenia_script_host_t* host,
                                                        NativeAssetObject* root_go) {
    if (!host || !host->vtable || !root_go || root_go->is_prefab_template ||
        !root_go->active_self || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    struct ScopeErase {
        std::unordered_set<NativeAssetObject*>& set;
        NativeAssetObject* key;
        ~ScopeErase() { set.erase(key); }
    };
    auto dfs = [&](auto&& fn, NativeAssetObject* go, int depth) -> void {
        if (!go || !go->active_self || go->is_prefab_template || depth > 24) return;
        if (!parent_change_notify_active_.insert(go).second) return;
        ScopeErase guard{parent_change_notify_active_, go};
        const auto comps_snap = go->components;
        for (auto* c : comps_snap) {
            if (!c || c->class_id != 114 || !c->enabled || c->destroyed ||
                c->is_prefab_template || c->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, c->gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
                obj != PROSCENIA_VM_HANDLE_NULL &&
                host->vtable->get_object_class(host, obj, &cls) == PROSCENIA_SCRIPT_OK &&
                host->vtable->find_method(host, cls, "OnTransformParentChanged", 0u, &m) ==
                    PROSCENIA_SCRIPT_OK &&
                m != PROSCENIA_VM_HANDLE_NULL) {
                char ebuf[128] = {};
                proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
                (void)host->vtable->invoke_method(host, m, obj, 0u, nullptr, nullptr, &eb);
            }
        }
        if (go->transform) {
            const auto ch_snap = go->transform->children;
            for (auto* ch : ch_snap) {
                if (ch && ch->owner_go) fn(fn, ch->owner_go, depth + 1);
            }
        }
    };
    dfs(dfs, root_go, 0);
}

const NativeAssetObject* UnityObjectBridge::find_by_instance_id(
    int32_t instance_id) const noexcept {
    if (instance_id == 0) return nullptr;
    for (const auto& up : objects_) {
        if (up && up->instance_id == instance_id) return up.get();
    }
    return nullptr;
}

float UnityObjectBridge::compute_audio_source_effective_volume(
    const NativeAssetObject* src, float extra_scale) const noexcept {
    if (!src || src->audio_mute || src->audio_paused || audio_listener_pause_) {
        return 0.0f;
    }
    const float src_vol = std::isfinite(src->audio_volume) ? std::max(0.0f, src->audio_volume) : 1.0f;
    const float scale = std::isfinite(extra_scale) ? std::max(0.0f, extra_scale) : 1.0f;
    const float listener_vol =
        std::isfinite(audio_listener_volume_) ? std::max(0.0f, audio_listener_volume_) : 1.0f;
    float gain = src_vol * scale * listener_vol;
    if (gain <= 0.0f) return 0.0f;

    const NativeAssetObject* cur = src->audio_output_mixer_group;
    for (int hop = 0; cur && hop < 32; ++hop) {
        const NativeAssetObject* mixer_obj = cur->audio_mixer_owner;
        const NativeAudioMixerData* mdata = nullptr;
        if (mixer_obj) {
            if (auto mit = audio_mixers_.find(mixer_obj); mit != audio_mixers_.end()) {
                mdata = &mit->second;
            }
        }
        const NativeAssetObject* next_parent = cur->audio_mixer_parent_group;
        if (mdata) {
            int32_t gidx = cur->audio_mixer_group_index;
            if (gidx < 0 || static_cast<size_t>(gidx) >= mdata->groups.size()) {
                for (size_t i = 0; i < mdata->groups.size(); ++i) {
                    if (mdata->groups[i].group_obj == cur ||
                        (cur->audio_mixer_group_has_guid &&
                         mdata->groups[i].guid == cur->audio_mixer_group_guid)) {
                        gidx = static_cast<int32_t>(i);
                        break;
                    }
                }
            }
            if (gidx >= 0 && static_cast<size_t>(gidx) < mdata->groups.size()) {
                const auto& g = mdata->groups[static_cast<size_t>(gidx)];
                if (g.mute) return 0.0f;
                float db = 0.0f;
                if (auto ov = mdata->param_overrides.find(g.volume_index);
                    ov != mdata->param_overrides.end()) {
                    db = ov->second;
                } else if (g.volume_index < mdata->default_values.size()) {
                    db = mdata->default_values[g.volume_index];
                }
                if (!std::isfinite(db) || db <= -80.0f) return 0.0f;
                gain *= std::pow(10.0f, std::clamp(db, -80.0f, 20.0f) / 20.0f);
                if (!next_parent && g.parent_index >= 0 &&
                    static_cast<size_t>(g.parent_index) < mdata->groups.size()) {
                    next_parent = mdata->groups[static_cast<size_t>(g.parent_index)].group_obj;
                }
            }
        }
        if (next_parent == cur) break;
        cur = next_parent;
    }
    return std::isfinite(gain) ? std::clamp(gain, 0.0f, 1.0f) : 0.0f;
}

void UnityObjectBridge::notify_audio_source_volume(const NativeAssetObject* src) const {
    if (!audio_volume_cb_ || !src || src->class_id != 82 || src->destroyed) return;
    audio_volume_cb_(*src, compute_audio_source_effective_volume(src));
}

void UnityObjectBridge::notify_all_audio_volumes(const NativeAssetObject* filter_mixer) const {
    if (!audio_volume_cb_) return;
    for (const auto& up : objects_) {
        const auto* src = up.get();
        if (!src || src->class_id != 82 || src->destroyed) continue;
        if (filter_mixer != nullptr) {
            if (!src->audio_output_mixer_group ||
                src->audio_output_mixer_group->audio_mixer_owner != filter_mixer) {
                continue;
            }
        }
        audio_volume_cb_(*src, compute_audio_source_effective_volume(src));
    }
}

void UnityObjectBridge::step_audio_sources(float dt) noexcept {
    if (dt <= 0.0f) return;
    for (auto& up : objects_) {
        if (!up || up->class_id != 82 || !up->audio_playing || up->audio_paused) continue;
        const auto* clip = up->bound_clip;
        if (!clip) {
            up->audio_playing = false;
            up->audio_time = 0.0f;
            continue;
        }
        const float pitch = up->audio_pitch > 0.0f ? up->audio_pitch : 0.0f;
        if (clip->audio_length > 0.0f) {
            up->audio_time += dt * pitch;
            if (up->audio_time >= clip->audio_length) {
                if (up->audio_loop) {
                    up->audio_time = std::fmod(up->audio_time, clip->audio_length);
                } else {
                    up->audio_playing = false;
                    up->audio_paused = false;
                    up->audio_time = 0.0f;
                }
            }
        } else if (!clip->audio_is_stream && !up->audio_loop) {
            up->audio_time += dt;
            if (up->audio_time >= 0.05f) {
                up->audio_playing = false;
                up->audio_paused = false;
                up->audio_time = 0.0f;
            }
        }
    }
}

namespace {

void build_anim_path_cache(NativeAssetObject* root_go,
                           std::unordered_map<uint32_t, NativeAssetObject*>& out_cache) {
    out_cache.clear();
    if (!root_go) return;
    out_cache.emplace(unity_crc32(""), root_go);
    auto walk_paths = [&](auto&& fn, NativeAssetObject* go, const std::string& prefix,
                          int depth) -> void {
        if (!go || !go->transform || depth > 24) return;
        for (auto* ch_tr : go->transform->children) {
            if (!ch_tr || !ch_tr->owner_go) continue;
            const std::string rel =
                prefix.empty() ? ch_tr->owner_go->name_utf8
                               : (prefix + "/" + ch_tr->owner_go->name_utf8);
            out_cache.emplace(unity_crc32(rel), ch_tr->owner_go);
            fn(fn, ch_tr->owner_go, rel, depth + 1);
        }
    };
    walk_paths(walk_paths, root_go, "", 0);
}

Quat euler_deg_to_quat_zxy(const Vec3& e) noexcept {
    constexpr float kHalfDegToRad = 3.14159265358979323846f / 360.0f;
    const float cx = std::cos(e.x * kHalfDegToRad);
    const float sx = std::sin(e.x * kHalfDegToRad);
    const float cy = std::cos(e.y * kHalfDegToRad);
    const float sy = std::sin(e.y * kHalfDegToRad);
    const float cz = std::cos(e.z * kHalfDegToRad);
    const float sz = std::sin(e.z * kHalfDegToRad);
    return Quat{
        cy * sx * cz + sy * cx * sz,
        sy * cx * cz - cy * sx * sz,
        cy * cx * sz - sy * sx * cz,
        cy * cx * cz + sy * sx * sz,
    };
}

Quat quat_mul_local(const Quat& a, const Quat& b) noexcept {
    Quat q{
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
    };
    const float len = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (len > 1e-6f) {
        q.x /= len;
        q.y /= len;
        q.z /= len;
        q.w /= len;
    } else {
        q = Quat::identity();
    }
    return q;
}

Vec3 quat_rotate_vec3_local(const Quat& q, const Vec3& v) noexcept {
    const float tx = 2.0f * (q.y * v.z - q.z * v.y);
    const float ty = 2.0f * (q.z * v.x - q.x * v.z);
    const float tz = 2.0f * (q.x * v.y - q.y * v.x);
    return Vec3{
        v.x + q.w * tx + (q.y * tz - q.z * ty),
        v.y + q.w * ty + (q.z * tx - q.x * tz),
        v.z + q.w * tz + (q.x * ty - q.y * tx),
    };
}

bool is_non_zero_vec3(const Vec3& v) noexcept {
    return std::fabs(v.x) > 1e-6f || std::fabs(v.y) > 1e-6f || std::fabs(v.z) > 1e-6f;
}

bool is_non_identity_quat(const Quat& q) noexcept {
    return std::fabs(q.x) > 1e-6f || std::fabs(q.y) > 1e-6f || std::fabs(q.z) > 1e-6f ||
           std::fabs(q.w - 1.0f) > 1e-5f;
}

} // namespace

void UnityObjectBridge::evaluate_anim_clip_on_hierarchy(
    proscenia_script_host_t* host, const NativeAnimClipData& clip_data, float sample_t,
    NativeAssetObject* root_go, std::unordered_map<uint32_t, NativeAssetObject*>& path_go_cache,
    const Vec3* root_offset_pos, const Quat* root_offset_rot) {
    if (!root_go || clip_data.bindings.empty()) return;
    const Vec3 off_pos = root_offset_pos ? *root_offset_pos : Vec3::zero();
    const Quat off_rot = root_offset_rot ? *root_offset_rot : Quat::identity();
    const bool has_root_pos_offset = is_non_zero_vec3(off_pos);
    const bool has_root_rot_offset = is_non_identity_quat(off_rot);
    if (path_go_cache.empty()) {
        build_anim_path_cache(root_go, path_go_cache);
    }

    auto eval_streamed_curve = [](const NativeAnimClipData& clip, uint32_t sc_idx,
                                  float t) -> std::optional<float> {
        bool found = false;
        float best_val = 0.0f;
        for (const auto& fr : clip.streamed_frames) {
            if (fr.time > t + 1e-5f) break;
            for (const auto& sk : fr.keys) {
                if (sk.curve_idx == sc_idx) {
                    const float dt_k = (fr.time > -1e30f) ? (t - fr.time) : 0.0f;
                    const float v =
                        ((sk.coeff[0] * dt_k + sk.coeff[1]) * dt_k + sk.coeff[2]) * dt_k +
                        sk.coeff[3];
                    if (std::isfinite(v)) {
                        best_val = v;
                        found = true;
                    }
                }
            }
        }
        return found ? std::optional<float>(best_val) : std::nullopt;
    };

    auto eval_muscle_clip_curve = [&](const NativeAnimClipData& clip, uint32_t curve_idx,
                                      float t) -> std::optional<float> {
        if (curve_idx < clip.streamed_curve_count) {
            return eval_streamed_curve(clip, curve_idx, t);
        }
        const uint32_t dense_rel = curve_idx - clip.streamed_curve_count;
        if (dense_rel < clip.dense_curve_count && clip.dense_frame_count > 0 &&
            !clip.dense_samples.empty()) {
            const float fpos =
                std::max(0.0f, (t - clip.dense_begin_time) * clip.dense_sample_rate);
            const int32_t f0 = std::min<int32_t>(static_cast<int32_t>(std::floor(fpos)),
                                                 clip.dense_frame_count - 1);
            const int32_t f1 = std::min<int32_t>(f0 + 1, clip.dense_frame_count - 1);
            const float alpha = std::clamp(fpos - static_cast<float>(f0), 0.0f, 1.0f);
            const size_t i0 = static_cast<size_t>(f0) * clip.dense_curve_count + dense_rel;
            const size_t i1 = static_cast<size_t>(f1) * clip.dense_curve_count + dense_rel;
            if (i0 < clip.dense_samples.size() && i1 < clip.dense_samples.size()) {
                return clip.dense_samples[i0] * (1.0f - alpha) + clip.dense_samples[i1] * alpha;
            }
            return std::nullopt;
        }
        const uint32_t const_rel = dense_rel - clip.dense_curve_count;
        if (const_rel < clip.const_curves.size()) {
            return clip.const_curves[const_rel];
        }
        return std::nullopt;
    };

    const uint32_t kAttrValue = unity_crc32("Value");
    const uint32_t kAttrIsActive = unity_crc32("m_IsActive");
    const uint32_t kAttrEnabled = unity_crc32("m_Enabled");
    const uint32_t kAttrPosX = unity_crc32("m_LocalPosition.x");
    const uint32_t kAttrPosY = unity_crc32("m_LocalPosition.y");
    const uint32_t kAttrPosZ = unity_crc32("m_LocalPosition.z");
    const uint32_t kAttrRotX = unity_crc32("m_LocalRotation.x");
    const uint32_t kAttrRotY = unity_crc32("m_LocalRotation.y");
    const uint32_t kAttrRotZ = unity_crc32("m_LocalRotation.z");
    const uint32_t kAttrRotW = unity_crc32("m_LocalRotation.w");
    const uint32_t kAttrScaleX = unity_crc32("m_LocalScale.x");
    const uint32_t kAttrScaleY = unity_crc32("m_LocalScale.y");
    const uint32_t kAttrScaleZ = unity_crc32("m_LocalScale.z");
    const uint32_t kAttrAnchPosX = unity_crc32("m_AnchoredPosition.x");
    const uint32_t kAttrAnchPosY = unity_crc32("m_AnchoredPosition.y");
    const uint32_t kAttrSizeDeltaX = unity_crc32("m_SizeDelta.x");
    const uint32_t kAttrSizeDeltaY = unity_crc32("m_SizeDelta.y");
    const uint32_t kAttrAnchorMinX = unity_crc32("m_AnchorMin.x");
    const uint32_t kAttrAnchorMinY = unity_crc32("m_AnchorMin.y");
    const uint32_t kAttrAnchorMaxX = unity_crc32("m_AnchorMax.x");
    const uint32_t kAttrAnchorMaxY = unity_crc32("m_AnchorMax.y");
    const uint32_t kAttrPivotX = unity_crc32("m_Pivot.x");
    const uint32_t kAttrPivotY = unity_crc32("m_Pivot.y");
    const uint32_t kAttrAlpha = unity_crc32("m_Alpha");
    const uint32_t kAttrInteractable = unity_crc32("m_Interactable");
    const uint32_t kAttrBlocksRaycasts = unity_crc32("m_BlocksRaycasts");
    const uint32_t kAttrColorR = unity_crc32("m_Color.r");
    const uint32_t kAttrColorG = unity_crc32("m_Color.g");
    const uint32_t kAttrColorB = unity_crc32("m_Color.b");
    const uint32_t kAttrColorA = unity_crc32("m_Color.a");
    const uint32_t kAttrFontColorR = unity_crc32("m_fontColor.r");
    const uint32_t kAttrFontColorG = unity_crc32("m_fontColor.g");
    const uint32_t kAttrFontColorB = unity_crc32("m_fontColor.b");
    const uint32_t kAttrFontColorA = unity_crc32("m_fontColor.a");
    const uint32_t kAttrFillAmount = unity_crc32("m_FillAmount");
    const uint32_t kFieldColorHash = unity_crc32("m_Color");
    const uint32_t kFieldFontColorHash = unity_crc32("m_fontColor");

    struct DirtyColorEntry {
        NativeAssetObject* comp = nullptr;
        bool is_font_color = false;
        Color color{1.0f, 1.0f, 1.0f, 1.0f};
    };
    std::vector<DirtyColorEntry> dirty_colors;
    auto mutate_ui_color = [&](NativeAssetObject* comp, bool is_font_color, int channel,
                               float val) {
        DirtyColorEntry* entry = nullptr;
        for (auto& e : dirty_colors) {
            if (e.comp == comp && e.is_font_color == is_font_color) {
                entry = &e;
                break;
            }
        }
        if (!entry) {
            const Color cur = read_live_ui_color(host, *comp, is_font_color || comp->ui_has_text,
                                                 is_font_color);
            dirty_colors.push_back(DirtyColorEntry{comp, is_font_color, cur});
            entry = &dirty_colors.back();
        }
        if (channel == 0) entry->color.r = val;
        else if (channel == 1) entry->color.g = val;
        else if (channel == 2) entry->color.b = val;
        else if (channel == 3) entry->color.a = val;
    };

    auto apply_binding_float = [&](NativeAssetObject* target_go,
                                   const NativeAnimClipData::GenericBinding& gb, float val) {
        if (!target_go || target_go->destroyed || !std::isfinite(val)) return;
        if (gb.type_id == 1 && gb.attr_hash == kAttrIsActive && gb.is_pptr == 0) {
            const bool want_active = (val != 0.0f);
            if (target_go->active_self != want_active) {
                target_go->active_self = want_active;
                if (want_active && is_go_hierarchy_active(target_go)) {
                    wake_go_subtree_on_activate(host, target_go, 0);
                } else if (!want_active) {
                    disable_go_subtree_on_deactivate(host, target_go, 0);
                }
            }
            return;
        }
        if (gb.type_id == 4 && target_go->transform) {
            const bool apply_pos_off = (gb.path_hash == 0u && has_root_pos_offset);
            if (gb.attr_hash == kAttrPosX)
                target_go->transform->local_position.x = apply_pos_off ? (off_pos.x + val) : val;
            else if (gb.attr_hash == kAttrPosY)
                target_go->transform->local_position.y = apply_pos_off ? (off_pos.y + val) : val;
            else if (gb.attr_hash == kAttrPosZ)
                target_go->transform->local_position.z = apply_pos_off ? (off_pos.z + val) : val;
            else if (gb.attr_hash == kAttrScaleX) target_go->transform->local_scale.x = val;
            else if (gb.attr_hash == kAttrScaleY) target_go->transform->local_scale.y = val;
            else if (gb.attr_hash == kAttrScaleZ) target_go->transform->local_scale.z = val;
            else if (gb.attr_hash == kAttrRotX) target_go->transform->local_rotation.x = val;
            else if (gb.attr_hash == kAttrRotY) target_go->transform->local_rotation.y = val;
            else if (gb.attr_hash == kAttrRotZ) target_go->transform->local_rotation.z = val;
            else if (gb.attr_hash == kAttrRotW) target_go->transform->local_rotation.w = val;
            return;
        }
        if (gb.type_id == 224 && gb.is_pptr == 0 && target_go->transform) {
            auto* rt = target_go->transform;
            if (gb.attr_hash == kAttrAnchPosX) rt->anchored_position.x = val;
            else if (gb.attr_hash == kAttrAnchPosY) rt->anchored_position.y = val;
            else if (gb.attr_hash == kAttrSizeDeltaX) rt->size_delta.x = val;
            else if (gb.attr_hash == kAttrSizeDeltaY) rt->size_delta.y = val;
            else if (gb.attr_hash == kAttrAnchorMinX) rt->anchor_min.x = val;
            else if (gb.attr_hash == kAttrAnchorMinY) rt->anchor_min.y = val;
            else if (gb.attr_hash == kAttrAnchorMaxX) rt->anchor_max.x = val;
            else if (gb.attr_hash == kAttrAnchorMaxY) rt->anchor_max.y = val;
            else if (gb.attr_hash == kAttrPivotX) rt->pivot.x = val;
            else if (gb.attr_hash == kAttrPivotY) rt->pivot.y = val;
            else if (gb.attr_hash == kAttrPosX) rt->local_position.x = val;
            else if (gb.attr_hash == kAttrPosY) rt->local_position.y = val;
            else if (gb.attr_hash == kAttrPosZ) rt->local_position.z = val;
            else if (gb.attr_hash == kAttrScaleX) rt->local_scale.x = val;
            else if (gb.attr_hash == kAttrScaleY) rt->local_scale.y = val;
            else if (gb.attr_hash == kAttrScaleZ) rt->local_scale.z = val;
            return;
        }
        if (gb.type_id == 225 && gb.is_pptr == 0) {
            for (auto* comp : target_go->components) {
                if (!comp || comp->class_id != 225 || comp->destroyed) continue;
                if (gb.attr_hash == kAttrAlpha) {
                    comp->canvas_alpha = std::clamp(val, 0.0f, 1.0f);
                    comp->canvas_alpha_touched = true;
                } else if (gb.attr_hash == kAttrInteractable) {
                    comp->canvas_interactable = (val != 0.0f);
                } else if (gb.attr_hash == kAttrBlocksRaycasts) {
                    comp->canvas_blocks_raycasts = (val != 0.0f);
                }
                return;
            }
            return;
        }
        if ((gb.type_id == 212 || gb.type_id == 23) && gb.is_pptr == 0 && gb.custom_type == 22u) {
            // Unity MaterialProperty curve (customType == 22): low 28 bits match
            // (unity_crc32(shaderPropName) & 0x0FFFFFFF); top 4 bits select float (8) or
            // color/vector channel (0..3). Store per-renderer in renderer_mpbs_.
            const uint32_t prop_kind = (gb.attr_hash >> 28u) & 0xFu;
            const uint32_t prop_crc28 = gb.attr_hash & 0x0FFFFFFFu;
            for (auto* comp : target_go->components) {
                if (!comp || comp->class_id != gb.type_id || comp->destroyed) continue;
                const NativeAssetObject* mat = get_renderer_material(comp);
                if (!mat) continue;
                if (prop_kind == 8u) {
                    if (auto mfit = material_floats_.find(mat); mfit != material_floats_.end()) {
                        for (const auto& kv : mfit->second) {
                            const int32_t pid = kv.first;
                            if (pid <= 0 || static_cast<size_t>(pid) > shader_prop_names_.size()) {
                                continue;
                            }
                            const auto& pname =
                                shader_prop_names_[static_cast<size_t>(pid - 1)];
                            if ((unity_crc32(pname) & 0x0FFFFFFFu) == prop_crc28) {
                                auto& mpb = renderer_mpbs_[comp];
                                bool updated = false;
                                for (auto& mkv : mpb.floats) {
                                    if (mkv.first == pid) {
                                        mkv.second = val;
                                        updated = true;
                                        break;
                                    }
                                }
                                if (!updated) mpb.floats.emplace_back(pid, val);
                                return;
                            }
                        }
                    }
                } else if (prop_kind <= 3u) {
                    if (auto mcit = material_colors_.find(mat); mcit != material_colors_.end()) {
                        for (const auto& kv : mcit->second) {
                            const int32_t pid = kv.first;
                            if (pid <= 0 || static_cast<size_t>(pid) > shader_prop_names_.size()) {
                                continue;
                            }
                            const auto& pname =
                                shader_prop_names_[static_cast<size_t>(pid - 1)];
                            if ((unity_crc32(pname) & 0x0FFFFFFFu) == prop_crc28) {
                                auto& mpb = renderer_mpbs_[comp];
                                Color* target_col = nullptr;
                                for (auto& mkv : mpb.colors) {
                                    if (mkv.first == pid) {
                                        target_col = &mkv.second;
                                        break;
                                    }
                                }
                                if (!target_col) {
                                    mpb.colors.emplace_back(pid, kv.second);
                                    target_col = &mpb.colors.back().second;
                                }
                                if (prop_kind == 0u) target_col->r = val;
                                else if (prop_kind == 1u) target_col->g = val;
                                else if (prop_kind == 2u) target_col->b = val;
                                else if (prop_kind == 3u) target_col->a = val;
                                return;
                            }
                        }
                    }
                }
            }
            return;
        }
        if (gb.type_id == 212 && gb.is_pptr == 0) {
            for (auto* comp : target_go->components) {
                if (!comp || comp->class_id != 212 || comp->destroyed) continue;
                if (gb.attr_hash == kAttrColorR) comp->sr_color.r = val;
                else if (gb.attr_hash == kAttrColorG) comp->sr_color.g = val;
                else if (gb.attr_hash == kAttrColorB) comp->sr_color.b = val;
                else if (gb.attr_hash == kAttrColorA) comp->sr_color.a = val;
                else if (gb.attr_hash == kAttrEnabled) {
                    comp->enabled = (val != 0.0f);
                    comp->renderer_enabled = comp->enabled;
                }
                return;
            }
            return;
        }
        if (gb.type_id != 114 || gb.is_pptr != 0) return;

        // UGUI Graphic.m_Color.{r,g,b,a} and TMP_Text.m_fontColor.{r,g,b,a} bindings.
        int color_ch = -1;
        bool is_font_col = false;
        if (gb.attr_hash == kAttrColorR) color_ch = 0;
        else if (gb.attr_hash == kAttrColorG) color_ch = 1;
        else if (gb.attr_hash == kAttrColorB) color_ch = 2;
        else if (gb.attr_hash == kAttrColorA) color_ch = 3;
        else if (gb.attr_hash == kAttrFontColorR) { color_ch = 0; is_font_col = true; }
        else if (gb.attr_hash == kAttrFontColorG) { color_ch = 1; is_font_col = true; }
        else if (gb.attr_hash == kAttrFontColorB) { color_ch = 2; is_font_col = true; }
        else if (gb.attr_hash == kAttrFontColorA) { color_ch = 3; is_font_col = true; }
        if (color_ch >= 0) {
            NativeAssetObject* match = nullptr;
            for (auto* comp : target_go->components) {
                if (!comp || comp->class_id != 114 || comp->destroyed) continue;
                if (is_font_col) {
                    if (comp->ui_has_text && comp->ui_is_tmp) { match = comp; break; }
                } else {
                    if (comp->ui_has_graphic) { match = comp; break; }
                    if (comp->ui_has_text && !match) match = comp;
                }
            }
            if (match) {
                mutate_ui_color(match, is_font_col, color_ch, val);
                return;
            }
        }
        if (gb.attr_hash == kAttrFillAmount) {
            for (auto* comp : target_go->components) {
                if (!comp || comp->class_id != 114 || comp->destroyed || !comp->ui_has_graphic) {
                    continue;
                }
                comp->ui_fill_amount = std::clamp(val, 0.0f, 1.0f);
                break;
            }
        }
        if (gb.attr_hash == kAttrEnabled) {
            for (auto* comp : target_go->components) {
                if (!comp || comp->class_id != 114 || comp->destroyed) continue;
                comp->enabled = (val != 0.0f);
                return;
            }
        }
        if (!host || !host->vtable || !host->vtable->resolve_handle ||
            !host->vtable->get_object_class) {
            return;
        }
        for (auto* comp : target_go->components) {
            if (!comp || comp->class_id != 114 || comp->destroyed ||
                comp->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, comp->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
                !obj ||
                host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK || !cls) {
                continue;
            }
            const uint64_t key =
                (static_cast<uint64_t>(cls) * 11400714819323198485ull) ^ gb.attr_hash;
            auto cit = anim_field_cache_.find(key);
            if (cit == anim_field_cache_.end()) {
                CachedAnimField cf{};
                if (gb.attr_hash == kAttrValue && host->vtable->find_method) {
                    proscenia_vm_method_t m_set = PROSCENIA_VM_HANDLE_NULL;
                    if (host->vtable->find_method(host, cls, "set_Value", 1u, &m_set) ==
                            PROSCENIA_SCRIPT_OK &&
                        m_set != PROSCENIA_VM_HANDLE_NULL) {
                        cf.setter = m_set;
                        cf.mode = 2;
                    }
                }
                if (cf.mode == 0 && host->vtable->get_serializable_fields &&
                    host->vtable->set_field_data) {
                    size_t need = 0;
                    if (host->vtable->get_serializable_fields(host, cls, nullptr, 0, &need) ==
                            PROSCENIA_SCRIPT_OK &&
                        need > 0) {
                        std::vector<proscenia_field_desc_t> flds(need);
                        if (host->vtable->get_serializable_fields(host, cls, flds.data(), need,
                                                                  &need) == PROSCENIA_SCRIPT_OK) {
                            for (const auto& f : flds) {
                                if (!f.name) continue;
                                if (unity_crc32(f.name) == gb.attr_hash &&
                                    (f.kind == PROSCENIA_FIELD_F32 ||
                                     f.kind == PROSCENIA_FIELD_I32 ||
                                     f.kind == PROSCENIA_FIELD_BOOL)) {
                                    cf.field_id = f.field_id;
                                    cf.kind = f.kind;
                                    cf.mode = 1;
                                    break;
                                }
                            }
                        }
                    }
                }
                cit = anim_field_cache_.emplace(key, cf).first;
            }
            if (cit->second.mode == 2 && cit->second.setter != PROSCENIA_VM_HANDLE_NULL &&
                host->vtable->invoke_method) {
                proscenia_value_t av{};
                av.kind = PROSCENIA_VAL_F32;
                av.as.f32 = val;
                (void)host->vtable->invoke_method(host, cit->second.setter, obj, 1u, &av, nullptr,
                                                  nullptr);
                return;
            }
            if (cit->second.mode == 1 && host->vtable->set_field_data) {
                if (cit->second.kind == PROSCENIA_FIELD_F32) {
                    (void)host->vtable->set_field_data(host, obj, cit->second.field_id,
                                                       cit->second.kind, &val, 4);
                } else if (cit->second.kind == PROSCENIA_FIELD_I32) {
                    const int32_t iv = static_cast<int32_t>(std::llround(val));
                    (void)host->vtable->set_field_data(host, obj, cit->second.field_id,
                                                       cit->second.kind, &iv, 4);
                } else if (cit->second.kind == PROSCENIA_FIELD_BOOL) {
                    const uint8_t bv = (val != 0.0f) ? 1u : 0u;
                    (void)host->vtable->set_field_data(host, obj, cit->second.field_id,
                                                       cit->second.kind, &bv, 1);
                }
                return;
            }
        }
    };

    // Track sequential curve cursors: continuous float curves occupy
    // [0, streamed_curve_count + dense + const) and discrete PPtr/int curves occupy
    // [streamed_curve_count, streamed_curve_count + streamed_discrete_count) inside streamed_frames.
    uint32_t curve_idx = 0u;
    uint32_t discrete_idx = 0u;
    for (const auto& gb : clip_data.bindings) {
        auto pit = path_go_cache.find(gb.path_hash);
        NativeAssetObject* target_go = (pit != path_go_cache.end()) ? pit->second : nullptr;
        if (gb.is_pptr != 0) {
            std::optional<float> val;
            if (clip_data.streamed_discrete_count > 0u) {
                val = eval_streamed_curve(
                    clip_data, clip_data.streamed_curve_count + discrete_idx, sample_t);
            }
            if (!val) {
                val = eval_muscle_clip_curve(clip_data, curve_idx, sample_t);
            }
            ++discrete_idx;
            if (clip_data.streamed_discrete_count == 0u) ++curve_idx;
            if (val && target_go && !target_go->destroyed &&
                !clip_data.pptr_curve_mapping.empty()) {
                size_t pptr_idx = 0u;
                const float raw_f = val.value();
                if (raw_f > 0.0f && raw_f < 1e-6f) {
                    uint32_t bits = 0u;
                    std::memcpy(&bits, &raw_f, sizeof(bits));
                    if (bits < clip_data.pptr_curve_mapping.size()) {
                        pptr_idx = static_cast<size_t>(bits);
                    }
                } else {
                    const long long ri = std::llround(raw_f);
                    pptr_idx = ri > 0 ? static_cast<size_t>(ri) : 0u;
                }
                if (pptr_idx < clip_data.pptr_curve_mapping.size()) {
                    NativeAssetObject* mapped = clip_data.pptr_curve_mapping[pptr_idx];
                    if (gb.type_id == 212) { // SpriteRenderer.m_Sprite
                        for (auto* comp : target_go->components) {
                            if (!comp || comp->class_id != 212 || comp->destroyed) continue;
                            comp->sr_sprite = mapped;
                            break;
                        }
                    } else if (gb.type_id == 114) { // UGUI Image.m_Sprite
                        for (auto* comp : target_go->components) {
                            if (!comp || comp->class_id != 114 || comp->destroyed ||
                                !comp->ui_has_graphic) {
                                continue;
                            }
                            comp->ui_sprite = mapped;
                            break;
                        }
                    }
                }
            }
            continue;
        }
        if (gb.type_id == 4 && gb.is_pptr == 0 && gb.attr_hash >= 1u && gb.attr_hash <= 4u) {
            const uint32_t width = (gb.attr_hash == 2u) ? 4u : 3u;
            if (target_go && !target_go->destroyed && target_go->transform) {
                const bool apply_root_off =
                    (gb.path_hash == 0u && (has_root_pos_offset || has_root_rot_offset));
                if (gb.attr_hash == 1u) {
                    Vec3 p = apply_root_off ? Vec3::zero() : target_go->transform->local_position;
                    if (auto vx = eval_muscle_clip_curve(clip_data, curve_idx, sample_t);
                        vx && std::isfinite(vx.value())) {
                        p.x = vx.value();
                    }
                    if (auto vy = eval_muscle_clip_curve(clip_data, curve_idx + 1u, sample_t);
                        vy && std::isfinite(vy.value())) {
                        p.y = vy.value();
                    }
                    if (auto vz = eval_muscle_clip_curve(clip_data, curve_idx + 2u, sample_t);
                        vz && std::isfinite(vz.value())) {
                        p.z = vz.value();
                    }
                    if (apply_root_off) {
                        const Vec3 rp = has_root_rot_offset ? quat_rotate_vec3_local(off_rot, p) : p;
                        target_go->transform->local_position =
                            Vec3{off_pos.x + rp.x, off_pos.y + rp.y, off_pos.z + rp.z};
                    } else {
                        target_go->transform->local_position = p;
                    }
                } else if (gb.attr_hash == 2u) {
                    Quat q = target_go->transform->local_rotation;
                    if (auto vx = eval_muscle_clip_curve(clip_data, curve_idx, sample_t);
                        vx && std::isfinite(vx.value())) {
                        q.x = vx.value();
                    }
                    if (auto vy = eval_muscle_clip_curve(clip_data, curve_idx + 1u, sample_t);
                        vy && std::isfinite(vy.value())) {
                        q.y = vy.value();
                    }
                    if (auto vz = eval_muscle_clip_curve(clip_data, curve_idx + 2u, sample_t);
                        vz && std::isfinite(vz.value())) {
                        q.z = vz.value();
                    }
                    if (auto vw = eval_muscle_clip_curve(clip_data, curve_idx + 3u, sample_t);
                        vw && std::isfinite(vw.value())) {
                        q.w = vw.value();
                    }
                    const float len = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
                    if (len > 1e-6f) {
                        q.x /= len; q.y /= len; q.z /= len; q.w /= len;
                    }
                    target_go->transform->local_rotation =
                        (gb.path_hash == 0u && has_root_rot_offset) ? quat_mul_local(off_rot, q)
                                                                    : q;
                } else if (gb.attr_hash == 3u) {
                    if (auto vx = eval_muscle_clip_curve(clip_data, curve_idx, sample_t);
                        vx && std::isfinite(vx.value())) {
                        target_go->transform->local_scale.x = vx.value();
                    }
                    if (auto vy = eval_muscle_clip_curve(clip_data, curve_idx + 1u, sample_t);
                        vy && std::isfinite(vy.value())) {
                        target_go->transform->local_scale.y = vy.value();
                    }
                    if (auto vz = eval_muscle_clip_curve(clip_data, curve_idx + 2u, sample_t);
                        vz && std::isfinite(vz.value())) {
                        target_go->transform->local_scale.z = vz.value();
                    }
                } else if (gb.attr_hash == 4u) {
                    // Unity localEulerAnglesRaw (degrees, intrinsic ZXY: R = Ry * Rx * Rz).
                    const auto vx = eval_muscle_clip_curve(clip_data, curve_idx, sample_t);
                    const auto vy = eval_muscle_clip_curve(clip_data, curve_idx + 1u, sample_t);
                    const auto vz = eval_muscle_clip_curve(clip_data, curve_idx + 2u, sample_t);
                    const float ex = (vx && std::isfinite(vx.value())) ? vx.value() : 0.0f;
                    const float ey = (vy && std::isfinite(vy.value())) ? vy.value() : 0.0f;
                    const float ez = (vz && std::isfinite(vz.value())) ? vz.value() : 0.0f;
                    Quat q = euler_deg_to_quat_zxy(Vec3{ex, ey, ez});
                    target_go->transform->local_rotation =
                        (gb.path_hash == 0u && has_root_rot_offset) ? quat_mul_local(off_rot, q)
                                                                    : q;
                }
            }
            curve_idx += width;
            continue;
        }
        if (target_go && !target_go->destroyed) {
            if (auto val = eval_muscle_clip_curve(clip_data, curve_idx, sample_t); val) {
                apply_binding_float(target_go, gb, val.value());
            }
        }
        curve_idx += 1u;
    }

    // Flush coalesced Graphic.m_Color / TMP_Text.m_fontColor updates to both cached native fields
    // and live managed structs so PlayerFrameRenderer::read_live_ui_color and C# scripts match.
    for (const auto& dc : dirty_colors) {
        if (!dc.comp || dc.comp->destroyed) continue;
        if (dc.is_font_color) {
            dc.comp->ui_text_color = dc.color;
        } else {
            if (dc.comp->ui_has_graphic) dc.comp->ui_color = dc.color;
            if (dc.comp->ui_has_text) dc.comp->ui_text_color = dc.color;
        }
        if (!host || !host->vtable || dc.comp->gc_handle == PROSCENIA_VM_HANDLE_NULL ||
            !host->vtable->resolve_handle || !host->vtable->get_object_class ||
            !host->vtable->get_serializable_fields || !host->vtable->box_value_bytes ||
            !host->vtable->set_field_data) {
            continue;
        }
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, dc.comp->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
            !obj ||
            host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK || !cls) {
            continue;
        }
        const uint32_t fhash = dc.is_font_color ? kFieldFontColorHash : kFieldColorHash;
        const char* fname = dc.is_font_color ? "m_fontColor" : "m_Color";
        const uint64_t key =
            (static_cast<uint64_t>(cls) * 11400714819323198485ull) ^ fhash;
        auto cit = anim_field_cache_.find(key);
        if (cit == anim_field_cache_.end()) {
            CachedAnimField cf{};
            size_t need = 0;
            if (host->vtable->get_serializable_fields(host, cls, nullptr, 0, &need) ==
                    PROSCENIA_SCRIPT_OK &&
                need > 0) {
                std::vector<proscenia_field_desc_t> flds(need);
                if (host->vtable->get_serializable_fields(host, cls, flds.data(), need, &need) ==
                    PROSCENIA_SCRIPT_OK) {
                    for (const auto& f : flds) {
                        if (!f.name) continue;
                        if (std::strcmp(f.name, fname) == 0 &&
                            f.kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE &&
                            f.value_class != PROSCENIA_VM_HANDLE_NULL) {
                            cf.field_id = f.field_id;
                            cf.kind = f.kind;
                            cf.value_class = f.value_class;
                            cf.mode = 3;
                            break;
                        }
                    }
                }
            }
            cit = anim_field_cache_.emplace(key, cf).first;
        }
        if (cit->second.mode == 3 && cit->second.value_class != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t boxed = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->box_value_bytes(host, cit->second.value_class, &dc.color,
                                              sizeof(Color), &boxed) == PROSCENIA_SCRIPT_OK &&
                boxed != PROSCENIA_VM_HANDLE_NULL) {
                (void)host->vtable->set_field_data(host, obj, cit->second.field_id,
                                                   PROSCENIA_FIELD_SERIALIZABLE_VALUE, &boxed,
                                                   sizeof(boxed));
            }
        }
    }
}

void UnityObjectBridge::step_animators(proscenia_script_host_t* host, float dt) {
    if (!host || !host->vtable || animators_.empty() || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    struct RawAnimStateInfo {
        int32_t m_Name = 0;
        int32_t m_Path = 0;
        float m_NormalizedTime = 0.0f;
        float m_Length = 0.0f;
        float m_Speed = 1.0f;
        float m_SpeedMultiplier = 1.0f;
        int32_t m_Tag = 0;
        int32_t m_Loop = 0;
    };
    auto make_state_info_obj = [&](const NativeAnimState& st, float clip_len,
                                   bool looping, float state_time) -> proscenia_vm_object_t {
        if (cls_anim_state_info_ == PROSCENIA_VM_HANDLE_NULL || !host->vtable->create_object ||
            !host->vtable->set_field_data) {
            return PROSCENIA_VM_HANDLE_NULL;
        }
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        char ebuf[128] = {};
        proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
        if (host->vtable->create_object(host, cls_anim_state_info_, &obj, &eb) !=
                PROSCENIA_SCRIPT_OK ||
            obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_VM_HANDLE_NULL;
        }
        RawAnimStateInfo raw{};
        raw.m_Name = static_cast<int32_t>(st.name_hash);
        raw.m_Path = static_cast<int32_t>(st.full_path_hash);
        raw.m_Length = clip_len > 0.0f ? clip_len : 1.0f;
        raw.m_Speed = st.speed;
        raw.m_SpeedMultiplier = 1.0f;
        raw.m_Loop = looping ? 1 : 0;
        raw.m_NormalizedTime = state_time / raw.m_Length;
        size_t need = 0;
        if (host->vtable->get_serializable_fields &&
            host->vtable->get_serializable_fields(host, cls_anim_state_info_, nullptr, 0, &need) ==
                PROSCENIA_SCRIPT_OK &&
            need > 0) {
            std::vector<proscenia_field_desc_t> flds(need);
            if (host->vtable->get_serializable_fields(host, cls_anim_state_info_, flds.data(), need,
                                                      &need) == PROSCENIA_SCRIPT_OK) {
                for (const auto& f : flds) {
                    if (!f.name) continue;
                    if (std::strcmp(f.name, "m_Name") == 0) {
                        host->vtable->set_field_data(host, obj, f.field_id, f.kind, &raw.m_Name, 4);
                    } else if (std::strcmp(f.name, "m_Path") == 0) {
                        host->vtable->set_field_data(host, obj, f.field_id, f.kind, &raw.m_Path, 4);
                    } else if (std::strcmp(f.name, "m_NormalizedTime") == 0) {
                        host->vtable->set_field_data(host, obj, f.field_id, f.kind,
                                                     &raw.m_NormalizedTime, 4);
                    } else if (std::strcmp(f.name, "m_Length") == 0) {
                        host->vtable->set_field_data(host, obj, f.field_id, f.kind, &raw.m_Length,
                                                     4);
                    } else if (std::strcmp(f.name, "m_Speed") == 0) {
                        host->vtable->set_field_data(host, obj, f.field_id, f.kind, &raw.m_Speed,
                                                     4);
                    } else if (std::strcmp(f.name, "m_SpeedMultiplier") == 0) {
                        host->vtable->set_field_data(host, obj, f.field_id, f.kind,
                                                     &raw.m_SpeedMultiplier, 4);
                    } else if (std::strcmp(f.name, "m_Tag") == 0) {
                        host->vtable->set_field_data(host, obj, f.field_id, f.kind, &raw.m_Tag, 4);
                    } else if (std::strcmp(f.name, "m_Loop") == 0) {
                        host->vtable->set_field_data(host, obj, f.field_id, f.kind, &raw.m_Loop, 4);
                    }
                }
            }
        }
        return obj;
    };

    for (auto& [anim_nat, ast] : animators_) {
        if (!anim_nat || !anim_nat->enabled || anim_nat->destroyed || anim_nat->is_prefab_template ||
            !ast.controller) {
            continue;
        }
        if (anim_nat->owner_go && !is_go_hierarchy_active(anim_nat->owner_go)) continue;
        auto cit = anim_controllers_.find(ast.controller);
        if (cit == anim_controllers_.end()) continue;
        const auto& ctrl = cit->second;
        if (ctrl.clips.empty()) continue;

        if (!ast.path_cache_built && anim_nat->owner_go) {
            ast.path_cache_built = true;
            build_anim_path_cache(anim_nat->owner_go, ast.path_go_cache);
        }

        const size_t layer_count = std::max<size_t>(1u, ast.cur_state_by_layer.size());
        if (ast.cur_state_by_layer.size() < layer_count) {
            ast.cur_state_by_layer.resize(layer_count, ast.cur_state_index);
        }
        if (ast.state_time_by_layer.size() < layer_count) {
            ast.state_time_by_layer.resize(layer_count, ast.state_time);
        }
        if (ast.layer_weights.size() < layer_count) {
            ast.layer_weights.resize(layer_count, 1.0f);
        }

        for (size_t li = 0; li < layer_count; ++li) {
            const float lw = (li == 0u) ? 1.0f : ast.layer_weights[li];
            int32_t s_idx = ast.cur_state_by_layer[li];
            auto load_state_clip = [&](int32_t idx, NativeAnimState& out_st,
                                       const NativeAnimClipData*& out_clip, float& out_len,
                                       bool& out_loop) {
                out_st = NativeAnimState{};
                out_clip = nullptr;
                out_len = 1.0f;
                out_loop = false;
                if (idx >= 0 && static_cast<size_t>(idx) < ctrl.states.size()) {
                    out_st = ctrl.states[static_cast<size_t>(idx)];
                    out_loop = out_st.loop;
                } else {
                    out_st.clip_index = 0;
                }
                if (out_st.clip_index >= 0 &&
                    static_cast<size_t>(out_st.clip_index) < ctrl.clips.size()) {
                    const auto* clip_nat = ctrl.clips[static_cast<size_t>(out_st.clip_index)];
                    if (auto clit = anim_clips_.find(clip_nat); clit != anim_clips_.end()) {
                        out_clip = &clit->second;
                        if (out_clip->stop_time > out_clip->start_time) {
                            out_len = out_clip->stop_time - out_clip->start_time;
                        }
                        out_loop = out_loop || out_clip->looping;
                    }
                }
            };
            NativeAnimState cur_st{};
            const NativeAnimClipData* clip_data = nullptr;
            float clip_len = 1.0f;
            bool looping = false;
            load_state_clip(s_idx, cur_st, clip_data, clip_len, looping);

            // Evaluate Mecanim parameter & exit-time transitions before sampling.
            auto eval_cond = [&](const NativeAnimCondition& c) -> bool {
                switch (c.mode) {
                case 1u: { // If (bool true or trigger set)
                    if (ast.param_triggers.count(c.event_id) > 0u) return true;
                    auto it = ast.param_bools.find(c.event_id);
                    return it != ast.param_bools.end() && it->second;
                }
                case 2u: { // IfNot (bool false)
                    auto it = ast.param_bools.find(c.event_id);
                    return it == ast.param_bools.end() || !it->second;
                }
                case 3u: { // Greater
                    if (auto it = ast.param_floats.find(c.event_id);
                        it != ast.param_floats.end()) {
                        return it->second > c.threshold;
                    }
                    if (auto it = ast.param_ints.find(c.event_id); it != ast.param_ints.end()) {
                        return static_cast<float>(it->second) > c.threshold;
                    }
                    return 0.0f > c.threshold;
                }
                case 4u: { // Less
                    if (auto it = ast.param_floats.find(c.event_id);
                        it != ast.param_floats.end()) {
                        return it->second < c.threshold;
                    }
                    if (auto it = ast.param_ints.find(c.event_id); it != ast.param_ints.end()) {
                        return static_cast<float>(it->second) < c.threshold;
                    }
                    return 0.0f < c.threshold;
                }
                case 6u: { // Equals
                    auto it = ast.param_ints.find(c.event_id);
                    const int32_t iv = it != ast.param_ints.end() ? it->second : 0;
                    return iv == static_cast<int32_t>(std::llround(c.threshold));
                }
                case 7u: { // NotEqual
                    auto it = ast.param_ints.find(c.event_id);
                    const int32_t iv = it != ast.param_ints.end() ? it->second : 0;
                    return iv != static_cast<int32_t>(std::llround(c.threshold));
                }
                default:
                    return false;
                }
            };
            auto all_conds_pass = [&](const NativeAnimTransition& tr) -> bool {
                for (const auto& c : tr.conditions) {
                    if (!eval_cond(c)) return false;
                }
                return true;
            };
            const float cur_norm_time =
                clip_len > 1e-5f ? (ast.state_time_by_layer[li] / clip_len) : 0.0f;
            const NativeAnimTransition* fired_tr = nullptr;
            if (li < ctrl.any_transitions_by_layer.size()) {
                for (const auto& tr : ctrl.any_transitions_by_layer[li]) {
                    if (tr.conditions.empty()) continue;
                    if (tr.dst_state >= ctrl.states.size()) continue;
                    if (!tr.can_transition_to_self &&
                        static_cast<int32_t>(tr.dst_state) == s_idx) {
                        continue;
                    }
                    if (all_conds_pass(tr)) {
                        fired_tr = &tr;
                        break;
                    }
                }
            }
            if (!fired_tr) {
                for (const auto& tr : cur_st.transitions) {
                    if (tr.dst_state >= ctrl.states.size()) continue;
                    if (!tr.has_exit_time && tr.conditions.empty()) continue;
                    if (tr.has_exit_time && cur_norm_time < tr.exit_time) continue;
                    if (all_conds_pass(tr)) {
                        fired_tr = &tr;
                        break;
                    }
                }
            }
            if (fired_tr) {
                for (const auto& c : fired_tr->conditions) {
                    ast.param_triggers.erase(c.event_id);
                }
                s_idx = static_cast<int32_t>(fired_tr->dst_state);
                ast.cur_state_by_layer[li] = s_idx;
                load_state_clip(s_idx, cur_st, clip_data, clip_len, looping);
                ast.state_time_by_layer[li] = std::max(0.0f, fired_tr->offset * clip_len);
                if (li == 0u) {
                    ast.initialized_smbs = false;
                }
            }

            if (li == 0u && !ast.initialized_smbs && !ctrl.behaviours.empty() &&
                anim_nat->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                ast.initialized_smbs = true;
                proscenia_vm_object_t anim_obj = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->resolve_handle(host, anim_nat->gc_handle, &anim_obj) ==
                        PROSCENIA_SCRIPT_OK &&
                    anim_obj != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_vm_object_t si_obj =
                        make_state_info_obj(cur_st, clip_len, looping, ast.state_time_by_layer[li]);
                    for (const auto* smb : ctrl.behaviours) {
                        if (!smb || smb->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
                        proscenia_vm_object_t smb_obj = PROSCENIA_VM_HANDLE_NULL;
                        proscenia_vm_class_t smb_cls = PROSCENIA_VM_HANDLE_NULL;
                        proscenia_vm_method_t m_enter = PROSCENIA_VM_HANDLE_NULL;
                        if (host->vtable->resolve_handle(host, smb->gc_handle, &smb_obj) !=
                                PROSCENIA_SCRIPT_OK ||
                            !smb_obj ||
                            host->vtable->get_object_class(host, smb_obj, &smb_cls) !=
                                PROSCENIA_SCRIPT_OK ||
                            !smb_cls) {
                            continue;
                        }
                        if (host->vtable->find_method(host, smb_cls, "OnStateEnter", 3u, &m_enter) ==
                                PROSCENIA_SCRIPT_OK &&
                            m_enter != PROSCENIA_VM_HANDLE_NULL) {
                            proscenia_value_t args[3]{};
                            args[0].kind = PROSCENIA_VAL_OBJECT;
                            args[0].as.obj = anim_obj;
                            args[1].kind = PROSCENIA_VAL_OBJECT;
                            args[1].as.obj = si_obj;
                            args[2].kind = PROSCENIA_VAL_I32;
                            args[2].as.i32 = 0;
                            char ebuf[512] = {};
                            proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
                            if (host->vtable->invoke_method(host, m_enter, smb_obj, 3u, args,
                                                            nullptr, &eb) != PROSCENIA_SCRIPT_OK) {
                                log_message(LogLevel::Warning,
                                            "SMB.OnStateEnter warning (" + smb->script_full_name +
                                                "): " + ebuf);
                            }
                        }
                    }
                }
            }

            if (clip_data && lw > 0.001f && !clip_data->bindings.empty() && anim_nat->owner_go) {
                const float raw_t = ast.state_time_by_layer[li];
                const float sample_t =
                    clip_data->start_time +
                    (looping ? std::fmod(std::max(0.0f, raw_t), clip_len)
                             : std::clamp(raw_t, 0.0f, clip_len));
                evaluate_anim_clip_on_hierarchy(host, *clip_data, sample_t, anim_nat->owner_go,
                                                ast.path_go_cache);
            }

            const float spd = (cur_st.speed > 0.0f ? cur_st.speed : 1.0f) *
                              (ast.speed > 0.0f ? ast.speed : 1.0f);
            float next_t = ast.state_time_by_layer[li] + (dt > 0.0f ? dt : 0.0f) * spd;
            if (looping && clip_len > 0.001f && next_t >= clip_len) {
                next_t = std::fmod(next_t, clip_len);
            }
            ast.state_time_by_layer[li] = next_t;
        }
        ast.cur_state_index = ast.cur_state_by_layer[0];
        ast.state_time = ast.state_time_by_layer[0];
    }
}

void UnityObjectBridge::invoke_player_loop_callbacks(proscenia_script_host_t* host) {
    if (!host || !host->vtable || player_loop_callbacks_.empty() ||
        !host->vtable->resolve_handle || !host->vtable->get_object_class ||
        !host->vtable->find_method || !host->vtable->invoke_method) {
        return;
    }
    const size_t n = player_loop_callbacks_.size();
    for (size_t i = 0; i < n; ++i) {
        const auto gh = player_loop_callbacks_[i].delegate_gc;
        if (gh == PROSCENIA_VM_HANDLE_NULL) continue;
        proscenia_vm_object_t del_obj = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_class_t del_cls = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_inv = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, gh, &del_obj) != PROSCENIA_SCRIPT_OK || !del_obj ||
            host->vtable->get_object_class(host, del_obj, &del_cls) != PROSCENIA_SCRIPT_OK ||
            !del_cls ||
            host->vtable->find_method(host, del_cls, "Invoke", 0u, &m_inv) != PROSCENIA_SCRIPT_OK ||
            !m_inv) {
            continue;
        }
        char ebuf[512] = {};
        proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
        if (host->vtable->invoke_method(host, m_inv, del_obj, 0u, nullptr, nullptr, &eb) !=
            PROSCENIA_SCRIPT_OK) {
            log_message(LogLevel::Warning,
                        "PlayerLoop callback warning (" + player_loop_callbacks_[i].phase_name +
                            "): " + ebuf);
        }
    }
}

void UnityObjectBridge::load_physics2d_settings() {
    if (physics2d_settings_loaded_) return;
    physics2d_settings_loaded_ = true;
    physics2d_layer_matrix_.fill(0xFFFFFFFFu);
    if (!assets_) return;
    auto ggm = assets_->load_file("globalgamemanagers");
    if (!ggm || !ggm.value()) return;
    for (const auto& obj : ggm.value()->file.objects) {
        if (obj.class_id != 19) continue; // Physics2DSettings
        auto ref = assets_->find_object(*ggm.value(), obj.path_id);
        if (!ref || ref.value().payload.size() < 132u) break;
        const auto pl = ref.value().payload;
        const ByteOrder bo =
            ggm.value()->file.header.big_endian ? ByteOrder::Big : ByteOrder::Little;
        const size_t base = pl.size() - 132u;
        BinaryReader r(pl.subspan(base, 132u), bo);
        auto cnt = r.read_u32();
        if (!cnt || cnt.value() != 32u) break;
        std::array<uint32_t, 32> mat{};
        bool ok = true;
        for (size_t i = 0; i < 32u; ++i) {
            auto mv = r.read_u32();
            if (!mv) {
                ok = false;
                break;
            }
            mat[i] = mv.value();
        }
        if (ok) physics2d_layer_matrix_ = mat;
        break;
    }
}

void UnityObjectBridge::step_physics_2d(proscenia_script_host_t* host, float /*fixed_dt*/) {
    load_physics2d_settings();
    if (objects_.empty()) return;

    struct World2D {
        Vec2 pos{0.0f, 0.0f};
        // 2x2 linear transform columns (c0 = right*sx, c1 = up*sy)
        Vec2 c0{1.0f, 0.0f};
        Vec2 c1{0.0f, 1.0f};
        Vec2 scale{1.0f, 1.0f};
    };
    auto compute_world2d = [](const NativeAssetObject* tr) -> World2D {
        World2D out{};
        if (!tr) return out;
        const NativeAssetObject* chain[64]{};
        int n = 0;
        for (const auto* cur = tr; cur && n < 64; cur = cur->parent) {
            chain[n++] = cur;
        }
        double px = 0.0, py = 0.0;
        double m00 = 1.0, m01 = 0.0, m10 = 0.0, m11 = 1.0;
        for (int i = n - 1; i >= 0; --i) {
            const auto* cur = chain[i];
            const auto& q = cur->local_rotation;
            const double qlen = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
            const double qx = qlen > 1e-6 ? q.x / qlen : 0.0;
            const double qy = qlen > 1e-6 ? q.y / qlen : 0.0;
            const double qz = qlen > 1e-6 ? q.z / qlen : 0.0;
            const double qw = qlen > 1e-6 ? q.w / qlen : 1.0;
            const double r00 = 1.0 - 2.0 * (qy * qy + qz * qz);
            const double r10 = 2.0 * (qx * qy + qz * qw);
            const double r01 = 2.0 * (qx * qy - qz * qw);
            const double r11 = 1.0 - 2.0 * (qx * qx + qz * qz);
            const double sx = cur->local_scale.x;
            const double sy = cur->local_scale.y;
            const double l00 = r00 * sx, l10 = r10 * sx;
            const double l01 = r01 * sy, l11 = r11 * sy;
            const double tx = cur->local_position.x;
            const double ty = cur->local_position.y;
            const double npx = px + m00 * tx + m01 * ty;
            const double npy = py + m10 * tx + m11 * ty;
            const double nm00 = m00 * l00 + m01 * l10;
            const double nm10 = m10 * l00 + m11 * l10;
            const double nm01 = m00 * l01 + m01 * l11;
            const double nm11 = m10 * l01 + m11 * l11;
            px = npx;
            py = npy;
            m00 = nm00;
            m10 = nm10;
            m01 = nm01;
            m11 = nm11;
        }
        out.pos = Vec2{static_cast<float>(px), static_cast<float>(py)};
        out.c0 = Vec2{static_cast<float>(m00), static_cast<float>(m10)};
        out.c1 = Vec2{static_cast<float>(m01), static_cast<float>(m11)};
        out.scale = Vec2{static_cast<float>(std::sqrt(m00 * m00 + m10 * m10)),
                         static_cast<float>(std::sqrt(m01 * m01 + m11 * m11))};
        return out;
    };
    auto shift_world2d = [&](NativeAssetObject* go, Vec2 delta) {
        if (!go || !go->transform || (delta.x == 0.0f && delta.y == 0.0f)) return;
        auto* tr = go->transform;
        if (!tr->parent) {
            tr->local_position.x += delta.x;
            tr->local_position.y += delta.y;
            return;
        }
        const World2D pw = compute_world2d(tr->parent);
        const double det = static_cast<double>(pw.c0.x) * pw.c1.y -
                           static_cast<double>(pw.c1.x) * pw.c0.y;
        if (std::fabs(det) > 1e-8) {
            const double inv_det = 1.0 / det;
            const double lx = (pw.c1.y * delta.x - pw.c0.y * delta.y) * inv_det;
            const double ly = (-pw.c1.x * delta.x + pw.c0.x * delta.y) * inv_det;
            tr->local_position.x += static_cast<float>(lx);
            tr->local_position.y += static_cast<float>(ly);
        } else {
            tr->local_position.x += delta.x;
            tr->local_position.y += delta.y;
        }
    };
    auto find_attached_rb2d = [](NativeAssetObject* go) -> NativeAssetObject* {
        int guard = 0;
        for (NativeAssetObject* cur = go; cur && guard++ < 32;) {
            for (auto* c : cur->components) {
                if (c && !c->destroyed && c->class_id == 50) return c;
            }
            cur = (cur->transform && cur->transform->parent) ? cur->transform->parent->owner_go
                                                             : nullptr;
        }
        return nullptr;
    };
    auto make_pair_key = [](int32_t a, int32_t b) -> uint64_t {
        const uint32_t ua = static_cast<uint32_t>(a);
        const uint32_t ub = static_cast<uint32_t>(b);
        return (ua < ub) ? ((static_cast<uint64_t>(ua) << 32u) | ub)
                         : ((static_cast<uint64_t>(ub) << 32u) | ua);
    };

    struct ColEntry {
        NativeAssetObject* col = nullptr;
        NativeAssetObject* go = nullptr;
        NativeAssetObject* rb = nullptr;
        Vec2 world_origin{0.0f, 0.0f};
        Vec2 center{0.0f, 0.0f};
        Vec2 half{0.5f, 0.5f};
        Vec2 scale{1.0f, 1.0f};
        float radius = 0.5f;
        uint32_t layer = 0u;
        int32_t id = 0;
        bool is_circle = false;
        bool is_poly = false;
        bool is_trigger = false;
        bool has_active_rb = false;
        bool is_dynamic = false;
    };
    std::vector<ColEntry> cols;
    cols.reserve(64u);
    for (const auto& up : objects_) {
        NativeAssetObject* c = up.get();
        if (!c || c->destroyed || c->is_prefab_template || !c->enabled) continue;
        const int32_t cid = c->class_id;
        if (cid != 58 && cid != 60 && cid != 61 && cid != 66 && cid != 70) continue;
        if (!c->owner_go || c->owner_go->destroyed || !is_go_hierarchy_active(c->owner_go)) continue;
        ColEntry e{};
        e.col = c;
        e.go = c->owner_go;
        e.rb = find_attached_rb2d(e.go);
        if (e.rb && !e.rb->rb2d_simulated) continue;
        e.layer = e.go->layer;
        e.id = c->instance_id;
        e.is_circle = (cid == 58);
        e.is_poly = (cid == 60 || cid == 66);
        e.is_trigger = c->col2d_is_trigger;
        if (e.rb && e.rb->rb2d_simulated && e.rb->rb2d_body_type != 2) {
            e.has_active_rb = true;
            e.is_dynamic = (e.rb->rb2d_body_type == 0);
        }
        const World2D w = compute_world2d(e.go->transform);
        e.world_origin = w.pos;
        e.scale = w.scale;
        e.center = Vec2{w.pos.x + c->col2d_offset.x * w.c0.x + c->col2d_offset.y * w.c1.x,
                        w.pos.y + c->col2d_offset.x * w.c0.y + c->col2d_offset.y * w.c1.y};
        if (e.is_circle) {
            e.radius = c->col2d_radius * std::max(w.scale.x, w.scale.y);
            e.half = Vec2{e.radius, e.radius};
        } else {
            e.half = Vec2{c->col2d_size.x * 0.5f * w.scale.x, c->col2d_size.y * 0.5f * w.scale.y};
            e.radius = std::max(e.half.x, e.half.y);
        }
        cols.push_back(e);
    }

    auto point_in_poly_paths = [](const std::vector<std::vector<Vec2>>& paths, Vec2 lp) -> bool {
        for (const auto& path : paths) {
            const size_t n = path.size();
            if (n < 3u) continue;
            bool inside = false;
            for (size_t i = 0u, j = n - 1u; i < n; j = i++) {
                const Vec2 a = path[j];
                const Vec2 b = path[i];
                const bool crosses = ((a.y > lp.y) != (b.y > lp.y));
                if (crosses) {
                    const float x_int = (b.x - a.x) * (lp.y - a.y) / (b.y - a.y) + a.x;
                    if (lp.x < x_int) inside = !inside;
                }
            }
            if (inside) return true;
        }
        return false;
    };

    auto test_overlap = [&](const ColEntry& a, const ColEntry& b, Vec2& out_normal,
                            float& out_depth, Vec2& out_pt) -> bool {
        // out_normal points from B toward A.
        if (a.is_poly || b.is_poly) {
            if (!a.is_trigger && !b.is_trigger) return false;
            const ColEntry& poly = a.is_poly ? a : b;
            const ColEntry& other = a.is_poly ? b : a;
            if (other.is_poly) return false;
            const auto* paths = bridge_detail::get_poly2d_paths(this, poly.col);
            if (!paths || paths->empty() || poly.scale.x <= 1e-6f || poly.scale.y <= 1e-6f) {
                return false;
            }
            const Vec2 lp{(other.center.x - poly.world_origin.x) / poly.scale.x -
                              poly.col->col2d_offset.x,
                          (other.center.y - poly.world_origin.y) / poly.scale.y -
                              poly.col->col2d_offset.y};
            if (!point_in_poly_paths(*paths, lp)) return false;
            out_normal = Vec2{0.0f, 1.0f};
            out_depth = 0.0f;
            out_pt = other.center;
            return true;
        }
        if (a.is_circle && b.is_circle) {
            const float dx = a.center.x - b.center.x;
            const float dy = a.center.y - b.center.y;
            const float rsum = a.radius + b.radius;
            const float d2 = dx * dx + dy * dy;
            if (d2 >= rsum * rsum) return false;
            const float d = std::sqrt(d2);
            if (d > 1e-5f) {
                out_normal = Vec2{dx / d, dy / d};
            } else {
                out_normal = Vec2{1.0f, 0.0f};
            }
            out_depth = rsum - d;
            out_pt = Vec2{b.center.x + out_normal.x * b.radius,
                          b.center.y + out_normal.y * b.radius};
            return true;
        }
        if (a.is_circle != b.is_circle) {
            const bool a_is_c = a.is_circle;
            const ColEntry& circ = a_is_c ? a : b;
            const ColEntry& box = a_is_c ? b : a;
            const float cx = std::clamp(circ.center.x, box.center.x - box.half.x,
                                        box.center.x + box.half.x);
            const float cy = std::clamp(circ.center.y, box.center.y - box.half.y,
                                        box.center.y + box.half.y);
            const float dx = circ.center.x - cx;
            const float dy = circ.center.y - cy;
            const float d2 = dx * dx + dy * dy;
            if (d2 >= circ.radius * circ.radius) return false;
            Vec2 n_b_to_c{0.0f, 0.0f};
            if (d2 > 1e-8f) {
                const float d = std::sqrt(d2);
                n_b_to_c = Vec2{dx / d, dy / d};
                out_depth = circ.radius - d;
                out_pt = Vec2{cx, cy};
            } else {
                const float px = box.half.x - std::fabs(circ.center.x - box.center.x);
                const float py = box.half.y - std::fabs(circ.center.y - box.center.y);
                if (px < py) {
                    n_b_to_c = Vec2{(circ.center.x >= box.center.x) ? 1.0f : -1.0f, 0.0f};
                    out_depth = px + circ.radius;
                } else {
                    n_b_to_c = Vec2{0.0f, (circ.center.y >= box.center.y) ? 1.0f : -1.0f};
                    out_depth = py + circ.radius;
                }
                out_pt = circ.center;
            }
            out_normal = a_is_c ? n_b_to_c : Vec2{-n_b_to_c.x, -n_b_to_c.y};
            return true;
        }
        const float dx = a.center.x - b.center.x;
        const float dy = a.center.y - b.center.y;
        const float ox = (a.half.x + b.half.x) - std::fabs(dx);
        const float oy = (a.half.y + b.half.y) - std::fabs(dy);
        if (ox <= 0.0f || oy <= 0.0f) return false;
        if (ox < oy) {
            out_normal = Vec2{dx >= 0.0f ? 1.0f : -1.0f, 0.0f};
            out_depth = ox;
            out_pt = Vec2{(a.center.x + b.center.x) * 0.5f,
                          (a.center.y + b.center.y) * 0.5f};
        } else {
            out_normal = Vec2{0.0f, dy >= 0.0f ? 1.0f : -1.0f};
            out_depth = oy;
            out_pt = Vec2{(a.center.x + b.center.x) * 0.5f,
                          (a.center.y + b.center.y) * 0.5f};
        }
        return true;
    };

    struct ContactRecord {
        int32_t id_a = 0;
        int32_t id_b = 0;
        Vec2 point{0.0f, 0.0f};
        Vec2 normal{0.0f, 1.0f}; // B -> A
        Vec2 rel_vel{0.0f, 0.0f};
    };
    std::unordered_map<uint64_t, ContactRecord> new_triggers;
    std::unordered_map<uint64_t, ContactRecord> new_collisions;

    for (size_t i = 0; i < cols.size(); ++i) {
        for (size_t j = i + 1u; j < cols.size(); ++j) {
            auto& a = cols[i];
            auto& b = cols[j];
            if (a.go == b.go) continue;
            if (!a.has_active_rb && !b.has_active_rb) continue;
            if (a.layer < 32u && b.layer < 32u &&
                ((physics2d_layer_matrix_[a.layer] & (1u << b.layer)) == 0u)) {
                continue;
            }
            const uint64_t key = make_pair_key(a.id, b.id);
            if (ignored_collider_pairs_2d_.count(key) > 0u) continue;
            // Broadphase AABB reject (skip for polygon containment tests).
            if (!a.is_poly && !b.is_poly) {
                if (std::fabs(a.center.x - b.center.x) > (a.half.x + b.half.x) ||
                    std::fabs(a.center.y - b.center.y) > (a.half.y + b.half.y)) {
                    continue;
                }
            }
            Vec2 normal{0.0f, 1.0f};
            float depth = 0.0f;
            Vec2 pt{0.0f, 0.0f};
            if (!test_overlap(a, b, normal, depth, pt)) continue;

            const Vec2 va = a.rb ? a.rb->rb2d_velocity : Vec2{0.0f, 0.0f};
            const Vec2 vb = b.rb ? b.rb->rb2d_velocity : Vec2{0.0f, 0.0f};
            ContactRecord rec{};
            rec.id_a = a.id;
            rec.id_b = b.id;
            rec.point = pt;
            rec.normal = normal;
            rec.rel_vel = Vec2{vb.x - va.x, vb.y - va.y};

            if (a.is_trigger || b.is_trigger) {
                new_triggers.emplace(key, rec);
            } else {
                new_collisions.emplace(key, rec);
                if (depth > 0.0f) {
                    if (a.is_dynamic && !b.is_dynamic) {
                        const Vec2 d{normal.x * depth, normal.y * depth};
                        shift_world2d(a.go, d);
                        a.center.x += d.x;
                        a.center.y += d.y;
                    } else if (b.is_dynamic && !a.is_dynamic) {
                        const Vec2 d{-normal.x * depth, -normal.y * depth};
                        shift_world2d(b.go, d);
                        b.center.x += d.x;
                        b.center.y += d.y;
                    } else if (a.is_dynamic && b.is_dynamic) {
                        const Vec2 da{normal.x * depth * 0.5f, normal.y * depth * 0.5f};
                        shift_world2d(a.go, da);
                        shift_world2d(b.go, Vec2{-da.x, -da.y});
                        a.center.x += da.x;
                        a.center.y += da.y;
                        b.center.x -= da.x;
                        b.center.y -= da.y;
                    }
                }
            }
        }
    }

    const bool can_dispatch =
        host && host->vtable && host->vtable->resolve_handle && host->vtable->get_object_class &&
        host->vtable->find_method && host->vtable->invoke_method;
    if (!can_dispatch) {
        active_triggers_2d_.clear();
        for (const auto& [k, _] : new_triggers) active_triggers_2d_.insert(k);
        active_collisions_2d_.clear();
        for (const auto& [k, _] : new_collisions) active_collisions_2d_.insert(k);
        return;
    }

    auto dispatch_msg = [&](NativeAssetObject* go, const char* method_name,
                            proscenia_vm_object_t arg_obj) {
        if (!go || go->destroyed || !is_go_hierarchy_active(go)) return;
        std::vector<NativeAssetObject*> comps;
        comps.reserve(go->components.size());
        for (auto* c : go->components) {
            if (c && !c->destroyed && c->class_id == 114 && c->enabled &&
                c->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                comps.push_back(c);
            }
        }
        for (auto* c : comps) {
            if (c->destroyed || !c->enabled || c->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
            if (go->destroyed) break;
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, c->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
                !obj ||
                host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK || !cls ||
                host->vtable->find_method(host, cls, method_name, 1u, &m) != PROSCENIA_SCRIPT_OK ||
                !m) {
                continue;
            }
            proscenia_value_t av{};
            av.kind = PROSCENIA_VAL_OBJECT;
            av.as.obj = arg_obj;
            char ebuf[512] = {};
            proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
            if (host->vtable->invoke_method(host, m, obj, 1u, &av, nullptr, &eb) !=
                PROSCENIA_SCRIPT_OK) {
                log_message(LogLevel::Error,
                            std::string("Physics2D.") + method_name + " error (" +
                                c->script_full_name + "): " + ebuf);
            }
        }
    };

    auto resolve_col_vm = [&](const NativeAssetObject* col) -> proscenia_vm_object_t {
        if (!col || col->destroyed || col->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_VM_HANDLE_NULL;
        }
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, col->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
            return obj;
        }
        return PROSCENIA_VM_HANDLE_NULL;
    };

    const proscenia_vm_class_t cls_collision2d =
        resolve_class(host, "UnityEngine.Physics2DModule", "UnityEngine", "Collision2D");
    const proscenia_vm_class_t cls_contact2d =
        resolve_class(host, "UnityEngine.Physics2DModule", "UnityEngine", "ContactPoint2D");
    std::vector<proscenia_field_desc_t> col2d_fields;
    if (cls_collision2d != PROSCENIA_VM_HANDLE_NULL && host->vtable->get_serializable_fields) {
        size_t need = 0;
        if (host->vtable->get_serializable_fields(host, cls_collision2d, nullptr, 0, &need) ==
                PROSCENIA_SCRIPT_OK &&
            need > 0) {
            col2d_fields.resize(need);
            if (host->vtable->get_serializable_fields(host, cls_collision2d, col2d_fields.data(),
                                                      need, &need) != PROSCENIA_SCRIPT_OK) {
                col2d_fields.clear();
            }
        }
    }
    auto make_collision2d_obj = [&](const NativeAssetObject* other_col,
                                    const NativeAssetObject* self_col,
                                    const NativeAssetObject* other_rb,
                                    const NativeAssetObject* self_rb, Vec2 pt, Vec2 normal,
                                    Vec2 rel_vel) -> proscenia_vm_object_t {
        if (cls_collision2d == PROSCENIA_VM_HANDLE_NULL || !host->vtable->create_object ||
            !host->vtable->set_field_data) {
            return PROSCENIA_VM_HANDLE_NULL;
        }
        proscenia_vm_object_t cobj = PROSCENIA_VM_HANDLE_NULL;
        char ebuf[128] = {};
        proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
        if (host->vtable->create_object(host, cls_collision2d, &cobj, &eb) != PROSCENIA_SCRIPT_OK ||
            cobj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_VM_HANDLE_NULL;
        }
        const int32_t oid = other_col ? other_col->instance_id : 0;
        const int32_t sid = self_col ? self_col->instance_id : 0;
        const int32_t orbid = other_rb ? other_rb->instance_id : 0;
        const int32_t srbid = self_rb ? self_rb->instance_id : 0;
        const int32_t enabled_i32 = 1;
        const int32_t contact_count = 1;

        proscenia_vm_object_t contacts_arr = PROSCENIA_VM_HANDLE_NULL;
        if (cls_contact2d != PROSCENIA_VM_HANDLE_NULL && host->vtable->create_object_array &&
            host->vtable->get_array_data && host->vtable->write_array_data) {
            if (host->vtable->create_object_array(host, cls_contact2d, nullptr, 1u, &contacts_arr,
                                                  &eb) == PROSCENIA_SCRIPT_OK &&
                contacts_arr != PROSCENIA_VM_HANDLE_NULL) {
                const void* raw = nullptr;
                size_t len = 0u, esz = 0u;
                struct ContactPoint2DLayout {
                    Vec2 point;
                    Vec2 normal;
                    Vec2 rel_vel;
                    float separation;
                    float normal_impulse;
                    float tangent_impulse;
                    int32_t collider;
                    int32_t other_collider;
                    int32_t rigidbody;
                    int32_t other_rigidbody;
                    int32_t enabled;
                };
                if (host->vtable->get_array_data(host, contacts_arr, &raw, &len, &esz) ==
                        PROSCENIA_SCRIPT_OK &&
                    len >= 1u && esz >= sizeof(ContactPoint2DLayout)) {
                    std::vector<uint8_t> elem(esz, 0u);
                    ContactPoint2DLayout cp{};
                    cp.point = pt;
                    cp.normal = normal;
                    cp.rel_vel = rel_vel;
                    cp.collider = oid;
                    cp.other_collider = sid;
                    cp.rigidbody = orbid;
                    cp.other_rigidbody = srbid;
                    cp.enabled = 1;
                    std::memcpy(elem.data(), &cp, sizeof(cp));
                    (void)host->vtable->write_array_data(host, contacts_arr, 0u, elem.data(), esz);
                }
            }
        }

        for (const auto& f : col2d_fields) {
            if (!f.name) continue;
            if (std::strcmp(f.name, "m_Collider") == 0) {
                (void)host->vtable->set_field_data(host, cobj, f.field_id, f.kind, &oid, 4);
            } else if (std::strcmp(f.name, "m_OtherCollider") == 0) {
                (void)host->vtable->set_field_data(host, cobj, f.field_id, f.kind, &sid, 4);
            } else if (std::strcmp(f.name, "m_Rigidbody") == 0) {
                (void)host->vtable->set_field_data(host, cobj, f.field_id, f.kind, &orbid, 4);
            } else if (std::strcmp(f.name, "m_OtherRigidbody") == 0) {
                (void)host->vtable->set_field_data(host, cobj, f.field_id, f.kind, &srbid, 4);
            } else if (std::strcmp(f.name, "m_Enabled") == 0) {
                (void)host->vtable->set_field_data(host, cobj, f.field_id, f.kind, &enabled_i32, 4);
            } else if (std::strcmp(f.name, "m_ContactCount") == 0) {
                (void)host->vtable->set_field_data(host, cobj, f.field_id, f.kind, &contact_count,
                                                   4);
            } else if (std::strcmp(f.name, "m_RelativeVelocity") == 0 &&
                       f.kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE &&
                       f.value_class != PROSCENIA_VM_HANDLE_NULL && host->vtable->box_value_bytes) {
                proscenia_vm_object_t bv = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->box_value_bytes(host, f.value_class, &rel_vel, sizeof(Vec2),
                                                  &bv) == PROSCENIA_SCRIPT_OK &&
                    bv != PROSCENIA_VM_HANDLE_NULL) {
                    (void)host->vtable->set_field_data(host, cobj, f.field_id, f.kind, &bv,
                                                       sizeof(bv));
                }
            } else if (contacts_arr != PROSCENIA_VM_HANDLE_NULL &&
                       (std::strcmp(f.name, "m_ReusedContacts") == 0 ||
                        std::strcmp(f.name, "m_LegacyContacts") == 0)) {
                (void)host->vtable->set_field_data(host, cobj, f.field_id, f.kind, &contacts_arr,
                                                   sizeof(contacts_arr));
            }
        }
        return cobj;
    };

    // Snapshot previous sets so we can swap active sets before invoking re-entrant callbacks.
    const std::unordered_set<uint64_t> prev_triggers = std::move(active_triggers_2d_);
    const std::unordered_set<uint64_t> prev_collisions = std::move(active_collisions_2d_);
    active_triggers_2d_.clear();
    for (const auto& [k, _] : new_triggers) active_triggers_2d_.insert(k);
    active_collisions_2d_.clear();
    for (const auto& [k, _] : new_collisions) active_collisions_2d_.insert(k);

    auto find_rb_for = [](const NativeAssetObject* col) -> const NativeAssetObject* {
        if (!col || !col->owner_go) return nullptr;
        for (const auto* c : col->owner_go->components) {
            if (c && !c->destroyed && c->class_id == 50) return c;
        }
        return nullptr;
    };

    for (const auto& [k, rec] : new_triggers) {
        const auto* a_col = find_by_instance_id(rec.id_a);
        const auto* b_col = find_by_instance_id(rec.id_b);
        if (!a_col || !b_col || a_col->destroyed || b_col->destroyed) continue;
        const char* fn = (prev_triggers.count(k) == 0u) ? "OnTriggerEnter2D" : "OnTriggerStay2D";
        if (auto bo = resolve_col_vm(b_col); bo != PROSCENIA_VM_HANDLE_NULL && a_col->owner_go) {
            dispatch_msg(a_col->owner_go, fn, bo);
        }
        a_col = find_by_instance_id(rec.id_a);
        b_col = find_by_instance_id(rec.id_b);
        if (a_col && b_col && !a_col->destroyed && !b_col->destroyed && b_col->owner_go) {
            if (auto ao = resolve_col_vm(a_col); ao != PROSCENIA_VM_HANDLE_NULL) {
                dispatch_msg(b_col->owner_go, fn, ao);
            }
        }
    }
    for (uint64_t k : prev_triggers) {
        if (new_triggers.count(k) > 0u) continue;
        const int32_t ida = static_cast<int32_t>(k >> 32u);
        const int32_t idb = static_cast<int32_t>(k & 0xFFFFFFFFu);
        const auto* a_col = find_by_instance_id(ida);
        const auto* b_col = find_by_instance_id(idb);
        if (!a_col || !b_col || a_col->destroyed || b_col->destroyed) continue;
        if (auto bo = resolve_col_vm(b_col); bo != PROSCENIA_VM_HANDLE_NULL && a_col->owner_go) {
            dispatch_msg(a_col->owner_go, "OnTriggerExit2D", bo);
        }
        a_col = find_by_instance_id(ida);
        b_col = find_by_instance_id(idb);
        if (a_col && b_col && !a_col->destroyed && !b_col->destroyed && b_col->owner_go) {
            if (auto ao = resolve_col_vm(a_col); ao != PROSCENIA_VM_HANDLE_NULL) {
                dispatch_msg(b_col->owner_go, "OnTriggerExit2D", ao);
            }
        }
    }

    for (const auto& [k, rec] : new_collisions) {
        const auto* a_col = find_by_instance_id(rec.id_a);
        const auto* b_col = find_by_instance_id(rec.id_b);
        if (!a_col || !b_col || a_col->destroyed || b_col->destroyed) continue;
        const char* fn =
            (prev_collisions.count(k) == 0u) ? "OnCollisionEnter2D" : "OnCollisionStay2D";
        const auto* a_rb = find_rb_for(a_col);
        const auto* b_rb = find_rb_for(b_col);
        if (a_col->owner_go) {
            auto cobj = make_collision2d_obj(b_col, a_col, b_rb, a_rb, rec.point, rec.normal,
                                             rec.rel_vel);
            if (cobj != PROSCENIA_VM_HANDLE_NULL) {
                dispatch_msg(a_col->owner_go, fn, cobj);
            }
        }
        a_col = find_by_instance_id(rec.id_a);
        b_col = find_by_instance_id(rec.id_b);
        if (a_col && b_col && !a_col->destroyed && !b_col->destroyed && b_col->owner_go) {
            a_rb = find_rb_for(a_col);
            b_rb = find_rb_for(b_col);
            auto cobj = make_collision2d_obj(a_col, b_col, a_rb, b_rb, rec.point,
                                             Vec2{-rec.normal.x, -rec.normal.y},
                                             Vec2{-rec.rel_vel.x, -rec.rel_vel.y});
            if (cobj != PROSCENIA_VM_HANDLE_NULL) {
                dispatch_msg(b_col->owner_go, fn, cobj);
            }
        }
    }
    for (uint64_t k : prev_collisions) {
        if (new_collisions.count(k) > 0u) continue;
        const int32_t ida = static_cast<int32_t>(k >> 32u);
        const int32_t idb = static_cast<int32_t>(k & 0xFFFFFFFFu);
        const auto* a_col = find_by_instance_id(ida);
        const auto* b_col = find_by_instance_id(idb);
        if (!a_col || !b_col || a_col->destroyed || b_col->destroyed) continue;
        if (a_col->owner_go) {
            auto cobj = make_collision2d_obj(b_col, a_col, find_rb_for(b_col), find_rb_for(a_col),
                                             Vec2{0.0f, 0.0f}, Vec2{0.0f, 0.0f},
                                             Vec2{0.0f, 0.0f});
            if (cobj != PROSCENIA_VM_HANDLE_NULL) {
                dispatch_msg(a_col->owner_go, "OnCollisionExit2D", cobj);
            }
        }
        a_col = find_by_instance_id(ida);
        b_col = find_by_instance_id(idb);
        if (a_col && b_col && !a_col->destroyed && !b_col->destroyed && b_col->owner_go) {
            auto cobj = make_collision2d_obj(a_col, b_col, find_rb_for(a_col), find_rb_for(b_col),
                                             Vec2{0.0f, 0.0f}, Vec2{0.0f, 0.0f},
                                             Vec2{0.0f, 0.0f});
            if (cobj != PROSCENIA_VM_HANDLE_NULL) {
                dispatch_msg(b_col->owner_go, "OnCollisionExit2D", cobj);
            }
        }
    }
}

void UnityObjectBridge::invoke_canvas_will_render(proscenia_script_host_t* host) {
    if (in_canvas_will_render_ || !host || !host->vtable || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    const proscenia_vm_class_t cls_canvas =
        resolve_class(host, "UnityEngine.UIModule", "UnityEngine", "Canvas");
    if (cls_canvas == PROSCENIA_VM_HANDLE_NULL) {
        return;
    }
    in_canvas_will_render_ = true;
    auto call_static = [&](const char* name) {
        proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, cls_canvas, name, 0u, &m) == PROSCENIA_SCRIPT_OK &&
            m != PROSCENIA_VM_HANDLE_NULL) {
            char ebuf[512] = {};
            proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
            if (host->vtable->invoke_method(host, m, PROSCENIA_VM_HANDLE_NULL, 0u, nullptr,
                                            nullptr, &eb) != PROSCENIA_SCRIPT_OK) {
                log_message(LogLevel::Warning,
                            std::string("Canvas.") + name + " warning: " + ebuf);
            }
        }
    };
    // Per Unity Canvas public docs, PreWillRenderCanvases fires immediately before
    // WillRenderCanvases (which drives CanvasUpdateRegistry.PerformUpdate for UI layout).
    call_static("SendPreWillRenderCanvases");
    call_static("SendWillRenderCanvases");
    in_canvas_will_render_ = false;
}

void UnityObjectBridge::tick_behaviour_update(proscenia_script_host_t* host,
                                              const std::string& full_name_filter) {
    if (!host || !host->vtable || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return;
    }
    // Snapshot count so Update() adding new objects doesn't invalidate iteration.
    const size_t n = objects_.size();
    std::vector<const NativeAssetObject*> order;
    order.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const auto* nat = objects_[i].get();
        if (!nat || nat->class_id != 114 || nat->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
        if (nat->is_prefab_template || nat->destroyed) continue;
        if (!full_name_filter.empty() && nat->script_full_name != full_name_filter) continue;
        order.push_back(nat);
    }
    std::stable_sort(order.begin(), order.end(),
                     [](const NativeAssetObject* a, const NativeAssetObject* b) {
                         return a->execution_order < b->execution_order;
                     });
    auto invoke_named = [&](const char* method_name) {
        for (const auto* nat : order) {
            if (!nat->enabled || nat->destroyed) continue;
            if (nat->owner_go && !is_go_hierarchy_active(nat->owner_go)) continue;
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, nat->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
                obj == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
                cls == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_method_t m_upd = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, cls, method_name, 0u, &m_upd) == PROSCENIA_SCRIPT_OK &&
                m_upd != PROSCENIA_VM_HANDLE_NULL) {
                char err_buf[512] = {};
                proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
                if (host->vtable->invoke_method(host, m_upd, obj, 0u, nullptr, nullptr, &err) !=
                    PROSCENIA_SCRIPT_OK) {
                    log_message(LogLevel::Error,
                                std::string("Behaviour.") + method_name + " error (" +
                                    nat->script_full_name + "): " + err_buf);
                }
            }
        }
    };
    invoke_named("FixedUpdate");
    // Lightweight 2D kinematic integration for active non-static Rigidbody2D components.
    const float fixed_dt = (last_delta_time_ > 0.0f && last_delta_time_ < 0.1f)
                               ? last_delta_time_
                               : (1.0f / 50.0f);
    for (auto& up : objects_) {
        NativeAssetObject* rb = up.get();
        if (!rb || rb->destroyed || rb->is_prefab_template || rb->class_id != 50) continue;
        if (!rb->rb2d_simulated || rb->rb2d_body_type == 2) continue;
        if (rb->rb2d_velocity.x == 0.0f && rb->rb2d_velocity.y == 0.0f) continue;
        if (!rb->owner_go || !rb->owner_go->transform || !is_go_hierarchy_active(rb->owner_go)) {
            continue;
        }
        rb->owner_go->transform->local_position.x += rb->rb2d_velocity.x * fixed_dt;
        rb->owner_go->transform->local_position.y += rb->rb2d_velocity.y * fixed_dt;
    }
    step_physics_2d(host, fixed_dt);
    invoke_named("Update");
    step_animators(host, last_delta_time_);
    step_playable_directors(host, last_delta_time_);
    invoke_named("LateUpdate");
    invoke_player_loop_callbacks(host);
    invoke_canvas_will_render(host);
}

bool UnityObjectBridge::is_timeline_track_muted(
    proscenia_script_host_t* host, const NativeAssetObject* track_nat,
    const NativeTimelineTrack& tr) const noexcept {
    if (host && host->vtable && track_nat && track_nat->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
        host->vtable->resolve_handle && host->vtable->get_field_bytes) {
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, track_nat->gc_handle, &obj) ==
                PROSCENIA_SCRIPT_OK &&
            obj != PROSCENIA_VM_HANDLE_NULL) {
            uint8_t muted_flag = 0u;
            size_t got = 0u;
            if (host->vtable->get_field_bytes(host, obj, "m_Muted", &muted_flag,
                                              sizeof(muted_flag), &got) == PROSCENIA_SCRIPT_OK &&
                got == sizeof(muted_flag)) {
                return muted_flag != 0u;
            }
        }
    }
    return tr.muted;
}

void UnityObjectBridge::evaluate_playable_director(proscenia_script_host_t* host,
                                                   NativeAssetObject* pd, double time_sec,
                                                   int depth) {
    if (!pd || pd->destroyed || !pd->pd_playable_asset || depth > 8) return;
    auto tait = timeline_assets_.find(pd->pd_playable_asset);
    if (tait == timeline_assets_.end()) return;
    const auto& ta = tait->second;
    auto b_it = pd_scene_bindings_.find(pd);
    const std::vector<DirectorSceneBinding>* bindings =
        (b_it != pd_scene_bindings_.end()) ? &b_it->second : nullptr;
    auto e_it = pd_exposed_references_.find(pd);
    const std::vector<DirectorExposedReference>* exposed_refs =
        (e_it != pd_exposed_references_.end()) ? &e_it->second : nullptr;

    auto find_bound_obj = [&](const NativeAssetObject* track_nat) -> NativeAssetObject* {
        if (bindings) {
            for (const auto& b : *bindings) {
                if (b.key == track_nat && b.value && !b.value->destroyed) {
                    return b.value;
                }
            }
        }
        return nullptr;
    };
    auto find_bound_go = [&](const NativeAssetObject* track_nat,
                             NativeAssetObject* inherited_go) -> NativeAssetObject* {
        if (auto* v = find_bound_obj(track_nat)) {
            return (v->class_id == 1) ? v : v->owner_go;
        }
        return inherited_go;
    };
    auto resolve_control_target_go =
        [&](const NativeControlPlayableAsset& cpa) -> NativeAssetObject* {
        NativeAssetObject* ref = nullptr;
        if (cpa.source_go_exposed_id != 0 && exposed_refs) {
            for (const auto& er : *exposed_refs) {
                if (er.id == cpa.source_go_exposed_id && er.value && !er.value->destroyed) {
                    ref = er.value;
                    break;
                }
            }
        }
        if (!ref && cpa.source_go_default && !cpa.source_go_default->destroyed) {
            ref = cpa.source_go_default;
        }
        if (!ref) return nullptr;
        NativeAssetObject* go = (ref->class_id == 1) ? ref : ref->owner_go;
        if (!go || go->destroyed || go->is_prefab_template) return nullptr;
        return go;
    };

    auto& rt = pd_runtime_[pd];
    auto touch_enclosing_canvas_group = [](NativeAssetObject* start_go) {
        NativeAssetObject* cur = start_go;
        int guard = 0;
        while (cur && guard++ < 32) {
            bool has_canvas = false;
            for (auto* c : cur->components) {
                if (c && c->class_id == 223 && c->enabled) {
                    has_canvas = true;
                    break;
                }
            }
            if (has_canvas) {
                for (auto* c : cur->components) {
                    if (c && c->class_id == 225 && c->enabled && !c->canvas_alpha_touched &&
                        c->canvas_alpha > 0.01f) {
                        c->canvas_alpha_touched = true;
                    }
                }
            }
            cur = (cur->transform && cur->transform->parent) ? cur->transform->parent->owner_go
                                                             : nullptr;
        }
    };
    if (pd->owner_go) touch_enclosing_canvas_group(pd->owner_go);

    std::unordered_set<const NativeAssetObject*> visited;
    auto eval_track = [&](auto&& fn, NativeAssetObject* track_nat, NativeAssetObject* inherited_go,
                          int tdepth) -> void {
        if (!track_nat || tdepth > 16 || !visited.insert(track_nat).second) return;
        auto trit = timeline_tracks_.find(track_nat);
        if (trit == timeline_tracks_.end()) return;
        const auto& tr = trit->second;
        if (is_timeline_track_muted(host, track_nat, tr)) return;

        NativeAssetObject* target_go = find_bound_go(track_nat, inherited_go);
        if (target_go && !target_go->destroyed) {
            touch_enclosing_canvas_group(target_go);
        }
        if (tr.kind == TimelineTrackKind::Animation && target_go && !target_go->destroyed) {
            auto& path_cache = rt.path_cache_by_root[target_go];
            // Compose AnimationTrack root offset (TrackOffset.ApplySceneOffsets / ApplyTransformOffsets).
            Vec3 base_off_pos = tr.track_offset_pos;
            Quat base_off_rot = is_non_zero_vec3(tr.track_offset_euler)
                                    ? euler_deg_to_quat_zxy(tr.track_offset_euler)
                                    : Quat::identity();
            if (tr.track_offset_mode == 1 && target_go->transform) {
                auto [sit, inserted] = rt.scene_offset_initial_trs.emplace(
                    target_go,
                    std::make_pair(target_go->transform->local_position,
                                   target_go->transform->local_rotation));
                (void)inserted;
                const Vec3 rp = quat_rotate_vec3_local(sit->second.second, base_off_pos);
                base_off_pos = Vec3{sit->second.first.x + rp.x, sit->second.first.y + rp.y,
                                    sit->second.first.z + rp.z};
                base_off_rot = quat_mul_local(sit->second.second, base_off_rot);
            }
            if (!tr.clips.empty()) {
                const NativeTimelineClip* chosen = nullptr;
                for (const auto& c : tr.clips) {
                    if (time_sec >= c.start - 1e-6 && time_sec <= c.start + c.duration + 1e-6) {
                        chosen = &c;
                    }
                }
                if (!chosen) {
                    // Post-extrapolation from nearest preceding clip.
                    double best_end = -1e30;
                    for (const auto& c : tr.clips) {
                        const double end_t = c.start + c.duration;
                        if (end_t <= time_sec && end_t > best_end && c.post_extrap != 0) {
                            best_end = end_t;
                            chosen = &c;
                        }
                    }
                }
                if (!chosen) {
                    // Pre-extrapolation from nearest following clip.
                    double best_start = 1e30;
                    for (const auto& c : tr.clips) {
                        if (c.start >= time_sec && c.start < best_start && c.pre_extrap != 0) {
                            best_start = c.start;
                            chosen = &c;
                        }
                    }
                }
                if (chosen && chosen->asset) {
                    NativeAssetObject* clip_nat = chosen->asset;
                    int32_t loop_mode = 0;
                    Vec3 clip_off_pos = base_off_pos;
                    Quat clip_off_rot = base_off_rot;
                    if (auto apit = anim_playable_assets_.find(chosen->asset);
                        apit != anim_playable_assets_.end()) {
                        clip_nat = apit->second.clip;
                        loop_mode = apit->second.loop_mode;
                        if (is_non_zero_vec3(apit->second.offset_pos)) {
                            const Vec3 rp = is_non_identity_quat(clip_off_rot)
                                                ? quat_rotate_vec3_local(clip_off_rot,
                                                                         apit->second.offset_pos)
                                                : apit->second.offset_pos;
                            clip_off_pos = Vec3{clip_off_pos.x + rp.x, clip_off_pos.y + rp.y,
                                                clip_off_pos.z + rp.z};
                        }
                        if (is_non_zero_vec3(apit->second.offset_euler)) {
                            clip_off_rot = quat_mul_local(
                                clip_off_rot, euler_deg_to_quat_zxy(apit->second.offset_euler));
                        }
                    }
                    if (auto clit = anim_clips_.find(clip_nat); clit != anim_clips_.end()) {
                        const auto& clip_data = clit->second;
                        const double clip_len =
                            (clip_data.stop_time > clip_data.start_time)
                                ? static_cast<double>(clip_data.stop_time - clip_data.start_time)
                                : 0.0;
                        const double scale =
                            (std::isfinite(chosen->time_scale) && chosen->time_scale > 1e-6)
                                ? chosen->time_scale
                                : 1.0;
                        double local_t = (time_sec - chosen->start) * scale + chosen->clip_in;
                        bool should_loop =
                            (loop_mode == 1) || (loop_mode == 0 && clip_data.looping);
                        if (time_sec < chosen->start) {
                            if (chosen->pre_extrap == 1) {
                                local_t = chosen->clip_in;
                            } else if (chosen->pre_extrap == 2 && clip_len > 1e-5) {
                                local_t = std::fmod(local_t, clip_len);
                                if (local_t < 0.0) local_t += clip_len;
                            } else if (chosen->pre_extrap == 3 && clip_len > 1e-5) {
                                const double span = 2.0 * clip_len;
                                double p = std::fmod(std::fabs(local_t), span);
                                local_t = (p <= clip_len) ? p : (span - p);
                            }
                        } else if (time_sec > chosen->start + chosen->duration) {
                            if (chosen->post_extrap == 1) {
                                local_t = chosen->duration * scale + chosen->clip_in;
                            } else if (chosen->post_extrap == 2 && clip_len > 1e-5) {
                                should_loop = true;
                            } else if (chosen->post_extrap == 3 && clip_len > 1e-5) {
                                const double span = 2.0 * clip_len;
                                double p = std::fmod(std::max(0.0, local_t), span);
                                local_t = (p <= clip_len) ? p : (span - p);
                                should_loop = false;
                            }
                        }
                        if (should_loop && clip_len > 1e-5) {
                            local_t = std::fmod(std::max(0.0, local_t), clip_len);
                        } else {
                            local_t = std::clamp(local_t, 0.0, clip_len);
                        }
                        const float sample_t =
                            clip_data.start_time + static_cast<float>(local_t);
                        evaluate_anim_clip_on_hierarchy(host, clip_data, sample_t, target_go,
                                                        path_cache, &clip_off_pos, &clip_off_rot);
                    }
                }
            } else if (tr.infinite_clip) {
                if (auto clit = anim_clips_.find(tr.infinite_clip); clit != anim_clips_.end()) {
                    const auto& clip_data = clit->second;
                    const double clip_len =
                        (clip_data.stop_time > clip_data.start_time)
                            ? static_cast<double>(clip_data.stop_time - clip_data.start_time)
                            : 0.0;
                    const double local_t =
                        std::clamp(time_sec - tr.infinite_clip_time_offset, 0.0, clip_len);
                    const float sample_t = clip_data.start_time + static_cast<float>(local_t);
                    Vec3 inf_off_pos = base_off_pos;
                    Quat inf_off_rot = base_off_rot;
                    if (is_non_zero_vec3(tr.infinite_clip_offset_pos)) {
                        const Vec3 rp = is_non_identity_quat(inf_off_rot)
                                            ? quat_rotate_vec3_local(inf_off_rot,
                                                                     tr.infinite_clip_offset_pos)
                                            : tr.infinite_clip_offset_pos;
                        inf_off_pos = Vec3{inf_off_pos.x + rp.x, inf_off_pos.y + rp.y,
                                           inf_off_pos.z + rp.z};
                    }
                    if (is_non_zero_vec3(tr.infinite_clip_offset_euler)) {
                        inf_off_rot = quat_mul_local(
                            inf_off_rot, euler_deg_to_quat_zxy(tr.infinite_clip_offset_euler));
                    }
                    evaluate_anim_clip_on_hierarchy(host, clip_data, sample_t, target_go,
                                                    path_cache, &inf_off_pos, &inf_off_rot);
                }
            }
        } else if (tr.kind == TimelineTrackKind::Activation && target_go && !target_go->destroyed) {
            rt.activation_initial_active.emplace(target_go, target_go->active_self);
            bool want_active = false;
            for (const auto& c : tr.clips) {
                if (time_sec >= c.start - 1e-6 && time_sec < c.start + c.duration) {
                    want_active = true;
                    break;
                }
            }
            if (target_go->active_self != want_active) {
                target_go->active_self = want_active;
                if (want_active && is_go_hierarchy_active(target_go)) {
                    wake_go_subtree_on_activate(host, target_go, 0);
                } else if (!want_active) {
                    disable_go_subtree_on_deactivate(host, target_go, 0);
                }
            }
        } else if (tr.kind == TimelineTrackKind::Control) {
            // Aggregate desired active state per controlled target GameObject across clips on this
            // ControlTrack so overlapping/sequential clips targeting the same object compose cleanly.
            std::unordered_map<NativeAssetObject*, bool> active_targets;
            for (const auto& c : tr.clips) {
                if (!c.asset) continue;
                auto cpait = control_playable_assets_.find(c.asset);
                if (cpait == control_playable_assets_.end()) continue;
                const auto& cpa = cpait->second;
                NativeAssetObject* ctrl_go = resolve_control_target_go(cpa);
                if (!ctrl_go) continue;
                const bool in_clip =
                    (time_sec >= c.start - 1e-6 && time_sec < c.start + c.duration);
                if (cpa.active) {
                    rt.control_initial_active.emplace(ctrl_go, ctrl_go->active_self);
                    auto [ait, ins] = active_targets.emplace(ctrl_go, false);
                    if (in_clip) ait->second = true;
                }
            }
            for (const auto& [ctrl_go, want_active] : active_targets) {
                if (ctrl_go->active_self != want_active) {
                    ctrl_go->active_self = want_active;
                    if (want_active && is_go_hierarchy_active(ctrl_go)) {
                        wake_go_subtree_on_activate(host, ctrl_go, 0);
                    } else if (!want_active) {
                        disable_go_subtree_on_deactivate(host, ctrl_go, 0);
                    }
                }
            }
            // Drive sub-PlayableDirectors controlled by active ControlPlayableAsset clips.
            for (const auto& c : tr.clips) {
                if (!c.asset) continue;
                auto cpait = control_playable_assets_.find(c.asset);
                if (cpait == control_playable_assets_.end()) continue;
                const auto& cpa = cpait->second;
                if (!cpa.update_director) continue;
                NativeAssetObject* ctrl_go = resolve_control_target_go(cpa);
                if (!ctrl_go) continue;
                const bool in_clip =
                    (time_sec >= c.start - 1e-6 && time_sec < c.start + c.duration);
                std::vector<NativeAssetObject*> sub_pds;
                std::unordered_set<const NativeAssetObject*> seen_sub;
                auto collect_sub_pds = [&](auto&& sfn, NativeAssetObject* go, int sdepth) -> void {
                    if (!go || go->destroyed || sdepth > 16 || !seen_sub.insert(go).second) return;
                    for (auto* comp : go->components) {
                        if (comp && comp->class_id == 320 && !comp->destroyed && comp != pd) {
                            sub_pds.push_back(comp);
                        }
                    }
                    if (cpa.search_hierarchy && go->transform) {
                        for (auto* ch : go->transform->children) {
                            if (ch && ch->owner_go) sfn(sfn, ch->owner_go, sdepth + 1);
                        }
                    }
                };
                collect_sub_pds(collect_sub_pds, ctrl_go, 0);
                const double scale =
                    (std::isfinite(c.time_scale) && c.time_scale > 1e-6) ? c.time_scale : 1.0;
                for (auto* sub_pd : sub_pds) {
                    if (in_clip) {
                        if (sub_pd->pd_duration <= 0.0) {
                            sub_pd->pd_duration = resolve_playable_director_duration(host, sub_pd);
                        }
                        const double sub_t =
                            std::max(0.0, (time_sec - c.start) * scale + c.clip_in);
                        sub_pd->pd_prev_time = sub_pd->pd_time;
                        sub_pd->pd_time = sub_t;
                        evaluate_playable_director(host, sub_pd, sub_t, depth + 1);
                    } else if (time_sec >= c.start + c.duration && cpa.director_on_clip_end != 2) {
                        sub_pd->pd_state = 0;
                        if (cpa.director_on_clip_end == 1) {
                            sub_pd->pd_time = 0.0;
                            apply_playable_director_post_playback(host, sub_pd, depth + 1);
                        }
                    }
                }
            }
        } else if (tr.kind == TimelineTrackKind::Audio) {
            NativeAssetObject* bound_src = find_bound_obj(track_nat);
            if (bound_src && bound_src->class_id != 82 && bound_src->class_id == 1) {
                NativeAssetObject* found_as = nullptr;
                for (auto* comp : bound_src->components) {
                    if (comp && comp->class_id == 82 && !comp->destroyed) {
                        found_as = comp;
                        break;
                    }
                }
                bound_src = found_as;
            }
            if (bound_src && bound_src->class_id == 82 && !bound_src->destroyed && audio_play_cb_) {
                for (size_t ci = 0; ci < tr.clips.size(); ++ci) {
                    const auto& c = tr.clips[ci];
                    if (!c.asset) continue;
                    if (time_sec >= c.start - 1e-6 && time_sec < c.start + c.duration) {
                        const uint64_t clip_key =
                            (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(track_nat)) *
                             1315423911ull) ^
                            static_cast<uint64_t>(ci);
                        if (rt.audio_clips_triggered.insert(clip_key).second) {
                            if (auto apit = audio_playable_assets_.find(c.asset);
                                apit != audio_playable_assets_.end() && apit->second.clip &&
                                !apit->second.clip->destroyed) {
                                const float vol = compute_audio_source_effective_volume(
                                    bound_src, tr.audio_volume * apit->second.volume);
                                audio_play_cb_(*bound_src, *apit->second.clip, apit->second.loop,
                                               vol, true);
                            }
                        }
                    }
                }
            }
        }

        NativeAssetObject* child_inherit =
            (tr.kind == TimelineTrackKind::Animation) ? target_go : nullptr;
        for (auto* child_tr : tr.children) {
            fn(fn, child_tr, child_inherit, tdepth + 1);
        }
    };

    for (auto* root_tr : ta.tracks) {
        eval_track(eval_track, root_tr, nullptr, 0);
    }
}

void UnityObjectBridge::apply_playable_director_post_playback(proscenia_script_host_t* host,
                                                              NativeAssetObject* pd, int depth) {
    if (!pd || pd->destroyed || !pd->pd_playable_asset || depth > 8) return;
    auto tait = timeline_assets_.find(pd->pd_playable_asset);
    if (tait == timeline_assets_.end()) return;
    auto b_it = pd_scene_bindings_.find(pd);
    const std::vector<DirectorSceneBinding>* bindings =
        (b_it != pd_scene_bindings_.end()) ? &b_it->second : nullptr;
    auto e_it = pd_exposed_references_.find(pd);
    const std::vector<DirectorExposedReference>* exposed_refs =
        (e_it != pd_exposed_references_.end()) ? &e_it->second : nullptr;
    auto rtit = pd_runtime_.find(pd);

    auto apply_active_state = [&](NativeAssetObject* target_go, bool want_active) {
        if (!target_go || target_go->destroyed || target_go->is_prefab_template) return;
        if (target_go->active_self != want_active) {
            target_go->active_self = want_active;
            if (want_active && is_go_hierarchy_active(target_go)) {
                wake_go_subtree_on_activate(host, target_go, 0);
            } else if (!want_active) {
                disable_go_subtree_on_deactivate(host, target_go, 0);
            }
        }
    };

    std::unordered_set<const NativeAssetObject*> visited;
    auto walk_post = [&](auto&& fn, NativeAssetObject* track_nat, int tdepth) -> void {
        if (!track_nat || tdepth > 16 || !visited.insert(track_nat).second) return;
        auto trit = timeline_tracks_.find(track_nat);
        if (trit == timeline_tracks_.end()) return;
        const auto& tr = trit->second;
        if (is_timeline_track_muted(host, track_nat, tr)) return;
        if (tr.kind == TimelineTrackKind::Activation && tr.activation_post_playback != 3 &&
            bindings) {
            NativeAssetObject* target_go = nullptr;
            for (const auto& b : *bindings) {
                if (b.key == track_nat && b.value && !b.value->destroyed) {
                    target_go = (b.value->class_id == 1) ? b.value : b.value->owner_go;
                    break;
                }
            }
            if (target_go && !target_go->destroyed) {
                bool want_active = target_go->active_self;
                if (tr.activation_post_playback == 0) want_active = true;
                else if (tr.activation_post_playback == 1) want_active = false;
                else if (tr.activation_post_playback == 2 && rtit != pd_runtime_.end()) {
                    if (auto init_it = rtit->second.activation_initial_active.find(target_go);
                        init_it != rtit->second.activation_initial_active.end()) {
                        want_active = init_it->second;
                    }
                }
                apply_active_state(target_go, want_active);
            }
        } else if (tr.kind == TimelineTrackKind::Control) {
            for (const auto& c : tr.clips) {
                if (!c.asset) continue;
                auto cpait = control_playable_assets_.find(c.asset);
                if (cpait == control_playable_assets_.end()) continue;
                const auto& cpa = cpait->second;
                if (!cpa.active || cpa.post_playback == 3) continue;
                NativeAssetObject* ref = nullptr;
                if (cpa.source_go_exposed_id != 0 && exposed_refs) {
                    for (const auto& er : *exposed_refs) {
                        if (er.id == cpa.source_go_exposed_id && er.value && !er.value->destroyed) {
                            ref = er.value;
                            break;
                        }
                    }
                }
                if (!ref && cpa.source_go_default && !cpa.source_go_default->destroyed) {
                    ref = cpa.source_go_default;
                }
                if (!ref) continue;
                NativeAssetObject* target_go = (ref->class_id == 1) ? ref : ref->owner_go;
                if (!target_go || target_go->destroyed || target_go->is_prefab_template) continue;
                bool want_active = target_go->active_self;
                if (cpa.post_playback == 0) want_active = true;
                else if (cpa.post_playback == 1) want_active = false;
                else if (cpa.post_playback == 2 && rtit != pd_runtime_.end()) {
                    if (auto init_it = rtit->second.control_initial_active.find(target_go);
                        init_it != rtit->second.control_initial_active.end()) {
                        want_active = init_it->second;
                    }
                }
                apply_active_state(target_go, want_active);
            }
        }
        for (auto* child_tr : tr.children) {
            fn(fn, child_tr, tdepth + 1);
        }
    };
    for (auto* root_tr : tait->second.tracks) {
        walk_post(walk_post, root_tr, 0);
    }
}

void UnityObjectBridge::step_playable_directors(proscenia_script_host_t* host, float dt) {
    if (dt <= 0.0f) return;
    const size_t n = objects_.size();
    for (size_t i = 0; i < n; ++i) {
        auto* pd = objects_[i].get();
        if (!pd || pd->destroyed || pd->is_prefab_template || pd->pd_state != 1) continue;
        if (pd->pd_time_update_mode == 3) continue; // DirectorUpdateMode.Manual
        if (pd->owner_go && !is_go_hierarchy_active(pd->owner_go)) continue;
        const double dur = (pd->pd_duration > 0.0) ? pd->pd_duration
                                                   : resolve_playable_director_duration(host, pd);
        if (pd->pd_duration <= 0.0 && dur > 0.0) pd->pd_duration = dur;
        if (!pd->pd_evaluated_initial) {
            pd->pd_evaluated_initial = true;
            evaluate_playable_director(host, pd, pd->pd_time);
            continue;
        }
        pd->pd_prev_time = pd->pd_time;
        pd->pd_time += static_cast<double>(dt) * pd->pd_speed;
        if (pd->pd_time >= dur) {
            if (pd->pd_wrap_mode == 1) { // DirectorWrapMode.Loop
                pd->pd_time = (dur > 1e-6) ? std::fmod(pd->pd_time, dur) : 0.0;
                if (auto rtit = pd_runtime_.find(pd); rtit != pd_runtime_.end()) {
                    rtit->second.audio_clips_triggered.clear();
                }
                evaluate_playable_director(host, pd, pd->pd_time);
            } else {
                evaluate_playable_director(host, pd, dur);
                const double stopped_at = pd->pd_time;
                pd->pd_time = (pd->pd_wrap_mode == 0) ? dur : 0.0;
                pd->pd_state = 0;
                pd->pd_done = true;
                pd->pd_evaluated_initial = false;
                if (auto rtit = pd_runtime_.find(pd); rtit != pd_runtime_.end()) {
                    rtit->second.audio_clips_triggered.clear();
                }
                apply_playable_director_post_playback(host, pd);
                log_message(LogLevel::Info,
                            "[PD] stopped " +
                                (pd->owner_go ? pd->owner_go->name_utf8 : pd->name_utf8) +
                                " t=" + std::to_string(stopped_at) + "/" + std::to_string(dur));
                if (host && host->vtable && host->vtable->resolve_handle &&
                    host->vtable->get_object_class && host->vtable->find_method &&
                    host->vtable->invoke_method && pd->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                    proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
                    proscenia_vm_method_t m_stop = PROSCENIA_VM_HANDLE_NULL;
                    if (host->vtable->resolve_handle(host, pd->gc_handle, &obj) ==
                            PROSCENIA_SCRIPT_OK &&
                        obj != PROSCENIA_VM_HANDLE_NULL &&
                        host->vtable->get_object_class(host, obj, &cls) == PROSCENIA_SCRIPT_OK &&
                        cls != PROSCENIA_VM_HANDLE_NULL &&
                        host->vtable->find_method(host, cls, "SendOnPlayableDirectorStop", 0u,
                                                  &m_stop) == PROSCENIA_SCRIPT_OK &&
                        m_stop != PROSCENIA_VM_HANDLE_NULL) {
                        (void)host->vtable->invoke_method(host, m_stop, obj, 0u, nullptr, nullptr,
                                                          nullptr);
                    }
                }
            }
        } else {
            evaluate_playable_director(host, pd, pd->pd_time);
        }
    }
}

bool UnityObjectBridge::is_selectable_interactable(proscenia_script_host_t* host,
                                                   const NativeAssetObject* comp) const {
    if (!host || !host->vtable || !comp || comp->gc_handle == PROSCENIA_VM_HANDLE_NULL ||
        !host->vtable->resolve_handle) {
        return true;
    }
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, comp->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
        obj == PROSCENIA_VM_HANDLE_NULL) {
        return true;
    }
    if (host->vtable->get_object_class && host->vtable->find_method &&
        host->vtable->invoke_method) {
        proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_inter = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->get_object_class(host, obj, &cls) == PROSCENIA_SCRIPT_OK &&
            cls != PROSCENIA_VM_HANDLE_NULL &&
            host->vtable->find_method(host, cls, "IsInteractable", 0u, &m_inter) ==
                PROSCENIA_SCRIPT_OK &&
            m_inter != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_value_t res{};
            char eb[64] = {};
            proscenia_error_buf_t ebuf{eb, sizeof(eb)};
            if (host->vtable->invoke_method(host, m_inter, obj, 0u, nullptr, &res, &ebuf) ==
                    PROSCENIA_SCRIPT_OK &&
                res.kind == PROSCENIA_VAL_BOOL) {
                return res.as.b != 0u;
            }
        }
    }
    if (host->vtable->get_field_bytes) {
        uint8_t flag = 1u;
        size_t got = 0u;
        if (host->vtable->get_field_bytes(host, obj, "m_Interactable", &flag, sizeof(flag),
                                          &got) == PROSCENIA_SCRIPT_OK &&
            got == sizeof(flag)) {
            return flag != 0u;
        }
    }
    return true;
}

bool UnityObjectBridge::invoke_button_click(proscenia_script_host_t* host,
                                            const NativeAssetObject* btn_comp,
                                            proscenia_error_buf_t* out_err) {
    if (!host || !host->vtable || !btn_comp || btn_comp->gc_handle == PROSCENIA_VM_HANDLE_NULL ||
        !host->vtable->resolve_handle || !host->vtable->get_object_class ||
        !host->vtable->find_method || !host->vtable->invoke_method) {
        return false;
    }
    if (!is_selectable_interactable(host, btn_comp)) {
        return false;
    }
    proscenia_vm_object_t btn_obj = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, btn_comp->gc_handle, &btn_obj) != PROSCENIA_SCRIPT_OK ||
        btn_obj == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    proscenia_vm_class_t btn_cls = PROSCENIA_VM_HANDLE_NULL;
    if (btn_comp->is_toggle) {
        proscenia_vm_method_t m_get_on = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_set_on = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->get_object_class(host, btn_obj, &btn_cls) != PROSCENIA_SCRIPT_OK ||
            host->vtable->find_method(host, btn_cls, "get_isOn", 0u, &m_get_on) !=
                PROSCENIA_SCRIPT_OK ||
            host->vtable->find_method(host, btn_cls, "set_isOn", 1u, &m_set_on) !=
                PROSCENIA_SCRIPT_OK) {
            return false;
        }
        proscenia_value_t cur{};
        if (host->vtable->invoke_method(host, m_get_on, btn_obj, 0u, nullptr, &cur, out_err) !=
            PROSCENIA_SCRIPT_OK) {
            return false;
        }
        proscenia_value_t next{};
        next.kind = PROSCENIA_VAL_BOOL;
        next.as.b = cur.as.b ? 0u : 1u;
        return host->vtable->invoke_method(host, m_set_on, btn_obj, 1u, &next, nullptr, out_err) ==
               PROSCENIA_SCRIPT_OK;
    }
    if (btn_comp->is_dropdown) {
        void* dd_ptr = nullptr;
        if (host->vtable->get_field_ptr) {
            (void)host->vtable->get_field_ptr(host, btn_obj, "m_Dropdown", &dd_ptr);
        }
        if (dd_ptr) {
            proscenia_vm_method_t m_hide = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->get_object_class(host, btn_obj, &btn_cls) == PROSCENIA_SCRIPT_OK &&
                host->vtable->find_method(host, btn_cls, "Hide", 0u, &m_hide) == PROSCENIA_SCRIPT_OK &&
                m_hide != PROSCENIA_VM_HANDLE_NULL) {
                return host->vtable->invoke_method(host, m_hide, btn_obj, 0u, nullptr, nullptr,
                                                   out_err) == PROSCENIA_SCRIPT_OK;
            }
        }
        proscenia_vm_method_t m_show = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->get_object_class(host, btn_obj, &btn_cls) != PROSCENIA_SCRIPT_OK ||
            host->vtable->find_method(host, btn_cls, "Show", 0u, &m_show) != PROSCENIA_SCRIPT_OK) {
            return false;
        }
        uint8_t valid_tpl = 0;
        if (host->vtable->get_field_bytes) {
            size_t sz = 0;
            (void)host->vtable->get_field_bytes(host, btn_obj, "validTemplate", &valid_tpl, 1, &sz);
        }
        if (!valid_tpl) {
            proscenia_vm_method_t m_setup = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, btn_cls, "SetupTemplate", 0u, &m_setup) ==
                    PROSCENIA_SCRIPT_OK &&
                m_setup != PROSCENIA_VM_HANDLE_NULL) {
                char sbuf[256] = {};
                proscenia_error_buf_t serr{sbuf, sizeof(sbuf)};
                (void)host->vtable->invoke_method(host, m_setup, btn_obj, 0u, nullptr, nullptr,
                                                  &serr);
            }
        }
        return host->vtable->invoke_method(host, m_show, btn_obj, 0u, nullptr, nullptr, out_err) ==
               PROSCENIA_SCRIPT_OK;
    }
    proscenia_vm_method_t m_get_click = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->get_object_class(host, btn_obj, &btn_cls) != PROSCENIA_SCRIPT_OK ||
        host->vtable->find_method(host, btn_cls, "get_onClick", 0u, &m_get_click) !=
            PROSCENIA_SCRIPT_OK) {
        return false;
    }
    proscenia_value_t ev_val{};
    if (host->vtable->invoke_method(host, m_get_click, btn_obj, 0u, nullptr, &ev_val, out_err) !=
            PROSCENIA_SCRIPT_OK ||
        ev_val.as.obj == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    proscenia_vm_class_t ev_cls = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_method_t m_invoke = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->get_object_class(host, ev_val.as.obj, &ev_cls) != PROSCENIA_SCRIPT_OK ||
        host->vtable->find_method(host, ev_cls, "Invoke", 0u, &m_invoke) != PROSCENIA_SCRIPT_OK) {
        return false;
    }
    return host->vtable->invoke_method(host, m_invoke, ev_val.as.obj, 0u, nullptr, nullptr,
                                       out_err) == PROSCENIA_SCRIPT_OK;
}

bool UnityObjectBridge::invoke_slider_set(proscenia_script_host_t* host,
                                          const NativeAssetObject* slider_comp,
                                          float normalized_value,
                                          proscenia_error_buf_t* out_err) {
    if (!host || !host->vtable || !slider_comp || slider_comp->gc_handle == PROSCENIA_VM_HANDLE_NULL ||
        !host->vtable->resolve_handle || !host->vtable->get_object_class ||
        !host->vtable->find_method || !host->vtable->invoke_method) {
        return false;
    }
    if (!is_selectable_interactable(host, slider_comp)) {
        return false;
    }
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, slider_comp->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
        obj == PROSCENIA_VM_HANDLE_NULL ||
        host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
        cls == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    proscenia_vm_method_t m_set = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->find_method(host, cls, "set_normalizedValue", 1u, &m_set) !=
            PROSCENIA_SCRIPT_OK ||
        m_set == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    proscenia_value_t arg{};
    arg.kind = PROSCENIA_VAL_F32;
    arg.as.f32 = std::clamp(normalized_value, 0.0f, 1.0f);
    return host->vtable->invoke_method(host, m_set, obj, 1u, &arg, nullptr, out_err) ==
           PROSCENIA_SCRIPT_OK;
}

const NativeAssetObject* UnityObjectBridge::get_slider_handle_transform(
    proscenia_script_host_t* host, const NativeAssetObject& slider_comp) const {
    if (!host || !host->vtable || !host->vtable->resolve_handle || !host->vtable->get_field_ptr ||
        slider_comp.gc_handle == PROSCENIA_VM_HANDLE_NULL) {
        return nullptr;
    }
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, slider_comp.gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
        obj == PROSCENIA_VM_HANDLE_NULL) {
        return nullptr;
    }
    void* handle_raw = nullptr;
    if (host->vtable->get_field_ptr(host, obj, "m_HandleRect", &handle_raw) != PROSCENIA_SCRIPT_OK ||
        !handle_raw) {
        return nullptr;
    }
    proscenia_value_t v{};
    v.kind = PROSCENIA_VAL_OBJECT;
    v.as.obj = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(handle_raw));
    return find_native(extract_native_ptr(host, v));
}

int32_t UnityObjectBridge::get_slider_direction(proscenia_script_host_t* host,
                                                const NativeAssetObject& slider_comp) const {
    if (!host || !host->vtable || !host->vtable->resolve_handle ||
        slider_comp.gc_handle == PROSCENIA_VM_HANDLE_NULL) {
        return 0;
    }
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, slider_comp.gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
        obj == PROSCENIA_VM_HANDLE_NULL) {
        return 0;
    }
    if (host->vtable->get_field_bytes) {
        int32_t dir = 0;
        size_t got = 0;
        if (host->vtable->get_field_bytes(host, obj, "m_Direction", &dir, sizeof(dir), &got) ==
                PROSCENIA_SCRIPT_OK &&
            got == sizeof(dir) && dir >= 0 && dir <= 3) {
            return dir;
        }
    }
    if (host->vtable->get_object_class && host->vtable->find_method &&
        host->vtable->invoke_method) {
        proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_dir = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->get_object_class(host, obj, &cls) == PROSCENIA_SCRIPT_OK && cls &&
            host->vtable->find_method(host, cls, "get_direction", 0u, &m_dir) ==
                PROSCENIA_SCRIPT_OK &&
            m_dir != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_value_t res{};
            if (host->vtable->invoke_method(host, m_dir, obj, 0u, nullptr, &res, nullptr) ==
                    PROSCENIA_SCRIPT_OK &&
                (res.kind == PROSCENIA_VAL_I32 || res.kind == PROSCENIA_VAL_U32) &&
                res.as.i32 >= 0 && res.as.i32 <= 3) {
                return res.as.i32;
            }
        }
    }
    return 0;
}

bool UnityObjectBridge::invoke_pointer_handler(proscenia_script_host_t* host,
                                               const NativeAssetObject* comp,
                                               proscenia_error_buf_t* out_err,
                                               uint32_t phase_mask) {
    if (!host || !host->vtable || !comp || comp->gc_handle == PROSCENIA_VM_HANDLE_NULL ||
        !host->vtable->resolve_handle || !host->vtable->get_object_class ||
        !host->vtable->find_method || !host->vtable->invoke_method) {
        return false;
    }
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, comp->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
        obj == PROSCENIA_VM_HANDLE_NULL ||
        host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
        cls == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    proscenia_vm_object_t ped = PROSCENIA_VM_HANDLE_NULL;
    const auto cls_ped =
        resolve_class(host, "UnityEngine.UI", "UnityEngine.EventSystems", "PointerEventData");
    const auto cls_es =
        resolve_class(host, "UnityEngine.UI", "UnityEngine.EventSystems", "EventSystem");
    proscenia_vm_object_t hit_go_obj = PROSCENIA_VM_HANDLE_NULL;
    if (comp->owner_go && comp->owner_go->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
        (void)host->vtable->resolve_handle(host, comp->owner_go->gc_handle, &hit_go_obj);
    }
    proscenia_vm_object_t ev_sys = PROSCENIA_VM_HANDLE_NULL;
    if (cls_es != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_vm_method_t m_cur = PROSCENIA_VM_HANDLE_NULL;
        proscenia_value_t es_val{};
        char ebuf[128] = {};
        proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
        if (host->vtable->find_method(host, cls_es, "get_current", 0u, &m_cur) ==
                PROSCENIA_SCRIPT_OK &&
            m_cur != PROSCENIA_VM_HANDLE_NULL &&
            host->vtable->invoke_method(host, m_cur, PROSCENIA_VM_HANDLE_NULL, 0u, nullptr, &es_val,
                                        &eb) == PROSCENIA_SCRIPT_OK &&
            es_val.as.obj != PROSCENIA_VM_HANDLE_NULL) {
            ev_sys = es_val.as.obj;
        }
        const bool is_down_phase = ((phase_mask & 0x02u) != 0u);
        if (is_down_phase && ev_sys != PROSCENIA_VM_HANDLE_NULL &&
            hit_go_obj != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_method_t m_sel = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, cls_es, "SetSelectedGameObject", 1u, &m_sel) ==
                    PROSCENIA_SCRIPT_OK &&
                m_sel != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_value_t sarg{};
                sarg.kind = PROSCENIA_VAL_OBJECT;
                sarg.as.obj = hit_go_obj;
                ebuf[0] = '\0';
                (void)host->vtable->invoke_method(host, m_sel, ev_sys, 1u, &sarg, nullptr, &eb);
            }
        }
    }
    if (cls_ped != PROSCENIA_VM_HANDLE_NULL && host->vtable->create_object) {
        const bool is_press_phase = ((phase_mask & 0x0Eu) != 0u);
        const bool is_scroll_phase = ((phase_mask & 0x20u) != 0u);
        char ebuf[128] = {};
        proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
        if (host->vtable->create_object(host, cls_ped, &ped, &eb) == PROSCENIA_SCRIPT_OK &&
            ped != PROSCENIA_VM_HANDLE_NULL) {
            if (ev_sys != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_method_t m_ctor = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->find_method(host, cls_ped, ".ctor", 1u, &m_ctor) ==
                        PROSCENIA_SCRIPT_OK &&
                    m_ctor != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_value_t carg{};
                    carg.kind = PROSCENIA_VAL_OBJECT;
                    carg.as.obj = ev_sys;
                    ebuf[0] = '\0';
                    (void)host->vtable->invoke_method(host, m_ctor, ped, 1u, &carg, nullptr, &eb);
                }
            }
            if (hit_go_obj != PROSCENIA_VM_HANDLE_NULL) {
                const char* enter_setter[1]{"set_pointerEnter"};
                const char* press_setters[4]{"set_pointerPress", "set_rawPointerPress",
                                             "set_pointerEnter", "set_pointerDrag"};
                const char* const* setters = is_press_phase ? press_setters : enter_setter;
                const size_t n_setters = is_press_phase ? 4u : 1u;
                for (size_t si = 0; si < n_setters; ++si) {
                    proscenia_vm_method_t ms = PROSCENIA_VM_HANDLE_NULL;
                    if (host->vtable->find_method(host, cls_ped, setters[si], 1u, &ms) ==
                            PROSCENIA_SCRIPT_OK &&
                        ms != PROSCENIA_VM_HANDLE_NULL) {
                        proscenia_value_t garg{};
                        garg.kind = PROSCENIA_VAL_OBJECT;
                        garg.as.obj = hit_go_obj;
                        ebuf[0] = '\0';
                        (void)host->vtable->invoke_method(host, ms, ped, 1u, &garg, nullptr, &eb);
                    }
                }
            }
            if (is_press_phase) {
                proscenia_vm_method_t m_cc = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->find_method(host, cls_ped, "set_clickCount", 1u, &m_cc) ==
                        PROSCENIA_SCRIPT_OK &&
                    m_cc != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_value_t iarg{};
                    iarg.kind = PROSCENIA_VAL_I32;
                    iarg.as.i32 = 1;
                    ebuf[0] = '\0';
                    (void)host->vtable->invoke_method(host, m_cc, ped, 1u, &iarg, nullptr, &eb);
                }
                proscenia_vm_method_t m_btn = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->find_method(host, cls_ped, "set_button", 1u, &m_btn) ==
                        PROSCENIA_SCRIPT_OK &&
                    m_btn != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_value_t barg{};
                    barg.kind = PROSCENIA_VAL_I32;
                    barg.as.i32 = 0; // InputButton.Left
                    ebuf[0] = '\0';
                    (void)host->vtable->invoke_method(host, m_btn, ped, 1u, &barg, nullptr, &eb);
                }
                proscenia_vm_method_t m_elig = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->find_method(host, cls_ped, "set_eligibleForClick", 1u, &m_elig) ==
                        PROSCENIA_SCRIPT_OK &&
                    m_elig != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_value_t earg{};
                    earg.kind = PROSCENIA_VAL_BOOL;
                    earg.as.b = 1u;
                    ebuf[0] = '\0';
                    (void)host->vtable->invoke_method(host, m_elig, ped, 1u, &earg, nullptr, &eb);
                }
            }
            proscenia_vm_method_t m_pid = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, cls_ped, "set_pointerId", 1u, &m_pid) ==
                    PROSCENIA_SCRIPT_OK &&
                m_pid != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_value_t parg_id{};
                parg_id.kind = PROSCENIA_VAL_I32;
                parg_id.as.i32 = -1; // PointerInputModule.kMouseLeftId
                ebuf[0] = '\0';
                (void)host->vtable->invoke_method(host, m_pid, ped, 1u, &parg_id, nullptr, &eb);
            }
            proscenia_vm_method_t m_pos = PROSCENIA_VM_HANDLE_NULL;
            proscenia_value_t parg{};
            parg.kind = PROSCENIA_VAL_VEC2;
            parg.as.v2 = {input_.mouse_x, input_.mouse_y};
            if (host->vtable->find_method(host, cls_ped, "set_position", 1u, &m_pos) ==
                    PROSCENIA_SCRIPT_OK &&
                m_pos != PROSCENIA_VM_HANDLE_NULL) {
                ebuf[0] = '\0';
                (void)host->vtable->invoke_method(host, m_pos, ped, 1u, &parg, nullptr, &eb);
            }
            if (is_press_phase &&
                host->vtable->find_method(host, cls_ped, "set_pressPosition", 1u, &m_pos) ==
                    PROSCENIA_SCRIPT_OK &&
                m_pos != PROSCENIA_VM_HANDLE_NULL) {
                ebuf[0] = '\0';
                (void)host->vtable->invoke_method(host, m_pos, ped, 1u, &parg, nullptr, &eb);
            }
            // Populate pointerCurrentRaycast / pointerPressRaycast (RaycastResult) with the
            // owning Canvas's GraphicRaycaster module so PointerEventData.pressEventCamera and
            // enterEventCamera resolve the ScreenSpaceCamera Canvas's worldCamera (public Unity
            // EventSystems.PointerEventData contract, required by TMP_TextUtilities.FindIntersectingLink).
            if ((host->vtable->capabilities & PROSCENIA_SCRIPT_CAP_WIN64_IL2CPP) != 0u) {
                const NativeAssetObject* raycaster_comp = nullptr;
                const NativeAssetObject* cur_tr =
                    comp->owner_go ? comp->owner_go->transform : nullptr;
                for (int depth = 0; cur_tr && depth < 64 && !raycaster_comp; ++depth) {
                    if (cur_tr->owner_go) {
                        for (const auto* c : cur_tr->owner_go->components) {
                            if (!c || !c->enabled || c->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                                continue;
                            }
                            if (c->script_full_name.find("GraphicRaycaster") != std::string::npos ||
                                c->script_full_name.find("BaseRaycaster") != std::string::npos) {
                                raycaster_comp = c;
                                break;
                            }
                        }
                    }
                    cur_tr = cur_tr->parent;
                }
                proscenia_vm_object_t rc_obj = PROSCENIA_VM_HANDLE_NULL;
                if (raycaster_comp) {
                    (void)host->vtable->resolve_handle(host, raycaster_comp->gc_handle, &rc_obj);
                }
                const auto cls_rr =
                    resolve_class(host, "UnityEngine.UI", "UnityEngine.EventSystems", "RaycastResult");
                proscenia_vm_object_t rr_obj = PROSCENIA_VM_HANDLE_NULL;
                if (cls_rr != PROSCENIA_VM_HANDLE_NULL &&
                    host->vtable->create_object(host, cls_rr, &rr_obj, &eb) == PROSCENIA_SCRIPT_OK &&
                    rr_obj != PROSCENIA_VM_HANDLE_NULL) {
                    if (rc_obj != PROSCENIA_VM_HANDLE_NULL && host->vtable->set_field_object) {
                        (void)host->vtable->set_field_object(host, rr_obj, "module", rc_obj);
                    }
                    if (hit_go_obj != PROSCENIA_VM_HANDLE_NULL && host->vtable->set_field_object) {
                        (void)host->vtable->set_field_object(host, rr_obj, "m_GameObject",
                                                             hit_go_obj);
                    }
                    if (host->vtable->get_serializable_fields && host->vtable->set_field_data &&
                        host->vtable->box_value_bytes) {
                        proscenia_field_desc_t rr_fields[24]{};
                        size_t rr_fcount = 0u;
                        if (host->vtable->get_serializable_fields(host, cls_rr, rr_fields, 24u,
                                                                  &rr_fcount) ==
                            PROSCENIA_SCRIPT_OK) {
                            const Vec2 sp{input_.mouse_x, input_.mouse_y};
                            for (size_t fi = 0; fi < rr_fcount; ++fi) {
                                const auto& fd = rr_fields[fi];
                                if (!fd.name) continue;
                                if (std::strcmp(fd.name, "screenPosition") == 0 &&
                                    fd.kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE &&
                                    fd.value_class != PROSCENIA_VM_HANDLE_NULL) {
                                    proscenia_vm_object_t boxed_sp = PROSCENIA_VM_HANDLE_NULL;
                                    if (host->vtable->box_value_bytes(host, fd.value_class, &sp,
                                                                      sizeof(sp), &boxed_sp) ==
                                            PROSCENIA_SCRIPT_OK &&
                                        boxed_sp != PROSCENIA_VM_HANDLE_NULL) {
                                        (void)host->vtable->set_field_data(
                                            host, rr_obj, fd.field_id, fd.kind, &boxed_sp,
                                            sizeof(boxed_sp));
                                    }
                                }
                            }
                        }
                    }
                    proscenia_value_t rr_arg{};
                    rr_arg.kind = PROSCENIA_VAL_OBJECT;
                    rr_arg.as.obj = rr_obj;
                    proscenia_vm_method_t m_cur_rc = PROSCENIA_VM_HANDLE_NULL;
                    if (host->vtable->find_method(host, cls_ped, "set_pointerCurrentRaycast", 1u,
                                                  &m_cur_rc) == PROSCENIA_SCRIPT_OK &&
                        m_cur_rc != PROSCENIA_VM_HANDLE_NULL) {
                        ebuf[0] = '\0';
                        (void)host->vtable->invoke_method(host, m_cur_rc, ped, 1u, &rr_arg, nullptr,
                                                          &eb);
                    }
                    if (is_press_phase) {
                        proscenia_vm_method_t m_press_rc = PROSCENIA_VM_HANDLE_NULL;
                        if (host->vtable->find_method(host, cls_ped, "set_pointerPressRaycast", 1u,
                                                      &m_press_rc) == PROSCENIA_SCRIPT_OK &&
                            m_press_rc != PROSCENIA_VM_HANDLE_NULL) {
                            ebuf[0] = '\0';
                            (void)host->vtable->invoke_method(host, m_press_rc, ped, 1u, &rr_arg,
                                                              nullptr, &eb);
                        }
                    }
                }
            }
            if (is_scroll_phase) {
                proscenia_vm_method_t m_sd = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->find_method(host, cls_ped, "set_scrollDelta", 1u, &m_sd) ==
                        PROSCENIA_SCRIPT_OK &&
                    m_sd != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_value_t sdarg{};
                    sdarg.kind = PROSCENIA_VAL_VEC2;
                    sdarg.as.v2 = {input_.scroll_x, input_.scroll_y};
                    ebuf[0] = '\0';
                    (void)host->vtable->invoke_method(host, m_sd, ped, 1u, &sdarg, nullptr, &eb);
                }
            }
        }
    }
    proscenia_value_t arg{};
    arg.kind = PROSCENIA_VAL_OBJECT;
    arg.as.obj = ped;
    bool invoked = false;
    constexpr struct {
        const char* name;
        uint32_t bit;
    } kHandlers[6]{
        {"OnPointerEnter", 1u},
        {"OnPointerDown", 2u},
        {"OnPointerUp", 4u},
        {"OnPointerClick", 8u},
        {"OnPointerExit", 16u},
        {"OnScroll", 32u},
    };
    for (const auto& h : kHandlers) {
        if ((phase_mask & h.bit) == 0u) continue;
        proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, cls, h.name, 1u, &m) == PROSCENIA_SCRIPT_OK &&
            m != PROSCENIA_VM_HANDLE_NULL) {
            if (host->vtable->invoke_method(host, m, obj, 1u, &arg, nullptr, out_err) ==
                PROSCENIA_SCRIPT_OK) {
                invoked = true;
            }
        }
    }
    return invoked;
}

void UnityObjectBridge::clear_event_system_selection(proscenia_script_host_t* host,
                                                     bool only_if_inactive) {
    if (!host || !host->vtable || !host->vtable->find_method || !host->vtable->invoke_method) {
        return;
    }
    const auto cls_es =
        resolve_class(host, "UnityEngine.UI", "UnityEngine.EventSystems", "EventSystem");
    if (cls_es == PROSCENIA_VM_HANDLE_NULL) return;
    proscenia_vm_method_t m_cur = PROSCENIA_VM_HANDLE_NULL;
    proscenia_value_t es_val{};
    char ebuf[128] = {};
    proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
    if (host->vtable->find_method(host, cls_es, "get_current", 0u, &m_cur) !=
            PROSCENIA_SCRIPT_OK ||
        m_cur == PROSCENIA_VM_HANDLE_NULL ||
        host->vtable->invoke_method(host, m_cur, PROSCENIA_VM_HANDLE_NULL, 0u, nullptr, &es_val,
                                    &eb) != PROSCENIA_SCRIPT_OK ||
        es_val.as.obj == PROSCENIA_VM_HANDLE_NULL) {
        return;
    }
    const proscenia_vm_object_t ev_sys = es_val.as.obj;
    proscenia_vm_method_t m_get_sel = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->find_method(host, cls_es, "get_currentSelectedGameObject", 0u, &m_get_sel) ==
            PROSCENIA_SCRIPT_OK &&
        m_get_sel != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_value_t sel_val{};
        ebuf[0] = '\0';
        if (host->vtable->invoke_method(host, m_get_sel, ev_sys, 0u, nullptr, &sel_val, &eb) ==
            PROSCENIA_SCRIPT_OK) {
            if (sel_val.kind != PROSCENIA_VAL_OBJECT ||
                sel_val.as.obj == PROSCENIA_VM_HANDLE_NULL) {
                return;
            }
            if (only_if_inactive) {
                bool alive_and_active = false;
                if (host->vtable->get_field_ptr) {
                    void* cached = nullptr;
                    if (host->vtable->get_field_ptr(host, sel_val.as.obj, "m_CachedPtr", &cached) ==
                            PROSCENIA_SCRIPT_OK &&
                        cached != nullptr) {
                        if (const auto* nat = find_native(cached);
                            nat && !nat->destroyed && is_go_hierarchy_active(nat)) {
                            alive_and_active = true;
                        }
                    }
                } else {
                    alive_and_active = true;
                }
                if (alive_and_active) return;
            }
        }
    } else if (only_if_inactive) {
        return;
    }
    proscenia_vm_method_t m_sel = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->find_method(host, cls_es, "SetSelectedGameObject", 1u, &m_sel) ==
            PROSCENIA_SCRIPT_OK &&
        m_sel != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_value_t sarg{};
        sarg.kind = PROSCENIA_VAL_OBJECT;
        sarg.as.obj = PROSCENIA_VM_HANDLE_NULL;
        ebuf[0] = '\0';
        (void)host->vtable->invoke_method(host, m_sel, ev_sys, 1u, &sarg, nullptr, &eb);
    }
}

std::string UnityObjectBridge::read_live_ui_text(proscenia_script_host_t* host,
                                                 const NativeAssetObject& comp) const {
    if (!host || !host->vtable || comp.gc_handle == PROSCENIA_VM_HANDLE_NULL ||
        !host->vtable->resolve_handle || !host->vtable->get_object_class ||
        !host->vtable->find_method || !host->vtable->invoke_method) {
        return comp.ui_text;
    }
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
        obj == PROSCENIA_VM_HANDLE_NULL) {
        return comp.ui_text;
    }
    proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_method_t m_gt = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
        host->vtable->find_method(host, cls, "get_text", 0u, &m_gt) != PROSCENIA_SCRIPT_OK) {
        return comp.ui_text;
    }
    char ebuf[128] = {};
    proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
    proscenia_value_t tv{};
    if (host->vtable->invoke_method(host, m_gt, obj, 0u, nullptr, &tv, &eb) != PROSCENIA_SCRIPT_OK) {
        return comp.ui_text;
    }
    if (tv.as.obj == PROSCENIA_VM_HANDLE_NULL) return {};
    // Allow up to 4096 UTF-16 code units so TMP typewriter strings with per-character
    // <alpha=#XX> or <color=#RRGGBBAA> tags are not truncated mid-line.
    std::string text = read_managed_string_utf8(host, tv.as.obj, 4096u);
    if (text.empty()) return text;

    // Respect TextMeshPro TMP_Text.maxVisibleCharacters (default 99999) for typewriter reveals.
    int32_t max_vis = -1;
    if (host->vtable->get_field_bytes) {
        size_t got = 0;
        int32_t fv = -1;
        if (host->vtable->get_field_bytes(host, obj, "m_maxVisibleCharacters", &fv, sizeof(fv),
                                          &got) == PROSCENIA_SCRIPT_OK &&
            got == sizeof(fv)) {
            max_vis = fv;
        }
    }
    if (max_vis < 0) {
        proscenia_vm_method_t m_mvc = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, cls, "get_maxVisibleCharacters", 0u, &m_mvc) ==
                PROSCENIA_SCRIPT_OK &&
            m_mvc != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_value_t mv{};
            ebuf[0] = '\0';
            if (host->vtable->invoke_method(host, m_mvc, obj, 0u, nullptr, &mv, &eb) ==
                    PROSCENIA_SCRIPT_OK &&
                mv.kind == PROSCENIA_VAL_I32) {
                max_vis = mv.as.i32;
            }
        }
    }
    if (max_vis == 0) {
        return {};
    }

    // Reconstruct per-character rich-text <color>/<size>/<alpha> from TMP_Text.m_textInfo when
    // TMP_Text has preprocessed or dynamically styled spans (e.g. ITextPreprocessor styling
    // <link> spans with highlight color and enlarged pointSize that are absent from raw m_text).
    // Basis: public TextMeshPro TMP_Text.textInfo / TMP_CharacterInfo documentation.
    bool maybe_preprocessed =
        (text.find("<link") != std::string::npos || text.find("<style") != std::string::npos);
    if (!maybe_preprocessed &&
        (comp.ui_is_tmp || comp.script_full_name.find("TMP") != std::string::npos) &&
        host->vtable->get_field_bytes) {
        proscenia_vm_object_t preproc = PROSCENIA_VM_HANDLE_NULL;
        size_t pp_got = 0u;
        if (host->vtable->get_field_bytes(host, obj, "m_TextPreprocessor", &preproc,
                                          sizeof(preproc), &pp_got) == PROSCENIA_SCRIPT_OK &&
            pp_got == sizeof(preproc) && preproc != PROSCENIA_VM_HANDLE_NULL) {
            maybe_preprocessed = true;
        }
    }
    if (maybe_preprocessed && text.find("<sprite") == std::string::npos &&
        host->vtable->get_field_bytes && host->vtable->get_array_data &&
        host->vtable->box_value_bytes) {
        proscenia_vm_object_t ti_obj = PROSCENIA_VM_HANDLE_NULL;
        size_t ti_got = 0u;
        if (host->vtable->get_field_bytes(host, obj, "m_textInfo", &ti_obj, sizeof(ti_obj),
                                          &ti_got) != PROSCENIA_SCRIPT_OK ||
            ti_got != sizeof(ti_obj) || ti_obj == PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_method_t m_gti = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->find_method(host, cls, "get_textInfo", 0u, &m_gti) ==
                    PROSCENIA_SCRIPT_OK &&
                m_gti != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_value_t tiv{};
                ebuf[0] = '\0';
                if (host->vtable->invoke_method(host, m_gti, obj, 0u, nullptr, &tiv, &eb) ==
                        PROSCENIA_SCRIPT_OK &&
                    tiv.kind == PROSCENIA_VAL_OBJECT) {
                    ti_obj = tiv.as.obj;
                }
            }
        }
        int32_t char_count = 0;
        proscenia_vm_object_t char_arr = PROSCENIA_VM_HANDLE_NULL;
        size_t cc_got = 0u, ca_got = 0u;
        if (ti_obj != PROSCENIA_VM_HANDLE_NULL &&
            host->vtable->get_field_bytes(host, ti_obj, "characterCount", &char_count,
                                          sizeof(char_count), &cc_got) == PROSCENIA_SCRIPT_OK &&
            cc_got == sizeof(char_count) && char_count > 0 && char_count <= 2048 &&
            host->vtable->get_field_bytes(host, ti_obj, "characterInfo", &char_arr,
                                          sizeof(char_arr), &ca_got) == PROSCENIA_SCRIPT_OK &&
            ca_got == sizeof(char_arr) && char_arr != PROSCENIA_VM_HANDLE_NULL) {
            const void* arr_ptr = nullptr;
            size_t arr_len = 0u, elem_sz = 0u;
            const auto cls_ci = const_cast<UnityObjectBridge*>(this)->resolve_class(
                host, "Unity.TextMeshPro", "TMPro", "TMP_CharacterInfo");
            if (cls_ci != PROSCENIA_VM_HANDLE_NULL &&
                host->vtable->get_array_data(host, char_arr, &arr_ptr, &arr_len, &elem_sz) ==
                    PROSCENIA_SCRIPT_OK &&
                arr_ptr && elem_sz > 0u && arr_len > 0u) {
                const size_t n_chars = std::min<size_t>(
                    static_cast<size_t>(char_count),
                    std::min<size_t>(arr_len, (max_vis > 0 && max_vis < 99999)
                                                  ? static_cast<size_t>(max_vis)
                                                  : static_cast<size_t>(char_count)));
                const float base_fs = read_live_ui_font_size(host, comp);
                const Color base_col = read_live_ui_color(host, comp, true, true);
                const uint8_t base_r =
                    static_cast<uint8_t>(std::clamp(std::round(base_col.r * 255.0f), 0.0f, 255.0f));
                const uint8_t base_g =
                    static_cast<uint8_t>(std::clamp(std::round(base_col.g * 255.0f), 0.0f, 255.0f));
                const uint8_t base_b =
                    static_cast<uint8_t>(std::clamp(std::round(base_col.b * 255.0f), 0.0f, 255.0f));

                struct StyledChar {
                    uint16_t u16 = 0u;
                    float pt_size = 0.0f;
                    uint8_t r = 255u, g = 255u, b = 255u, a = 255u;
                    bool visible = false;
                };
                std::vector<StyledChar> chars;
                chars.reserve(n_chars);
                bool has_sprite = false;
                bool has_style_diff = false;
                const auto* raw_bytes = static_cast<const uint8_t*>(arr_ptr);
                for (size_t ci = 0; ci < n_chars; ++ci) {
                    proscenia_vm_object_t boxed = PROSCENIA_VM_HANDLE_NULL;
                    if (host->vtable->box_value_bytes(host, cls_ci, raw_bytes + ci * elem_sz,
                                                      elem_sz, &boxed) != PROSCENIA_SCRIPT_OK ||
                        boxed == PROSCENIA_VM_HANDLE_NULL) {
                        has_sprite = true;
                        break;
                    }
                    int32_t etype = 0;
                    size_t got = 0u;
                    if (host->vtable->get_field_bytes(host, boxed, "elementType", &etype,
                                                      sizeof(etype), &got) == PROSCENIA_SCRIPT_OK &&
                        got == sizeof(etype) && etype != 0) {
                        has_sprite = true;
                        break;
                    }
                    StyledChar sc{};
                    (void)host->vtable->get_field_bytes(host, boxed, "character", &sc.u16,
                                                        sizeof(sc.u16), &got);
                    (void)host->vtable->get_field_bytes(host, boxed, "pointSize", &sc.pt_size,
                                                        sizeof(sc.pt_size), &got);
                    uint8_t col32[4]{base_r, base_g, base_b, 255u};
                    if (host->vtable->get_field_bytes(host, boxed, "color", col32, sizeof(col32),
                                                      &got) == PROSCENIA_SCRIPT_OK &&
                        got == sizeof(col32)) {
                        sc.r = col32[0];
                        sc.g = col32[1];
                        sc.b = col32[2];
                        sc.a = col32[3];
                    }
                    uint8_t vis = 0u;
                    if (host->vtable->get_field_bytes(host, boxed, "isVisible", &vis, sizeof(vis),
                                                      &got) == PROSCENIA_SCRIPT_OK &&
                        got == sizeof(vis)) {
                        sc.visible = (vis != 0u);
                    }
                    if (sc.visible) {
                        if (sc.pt_size > 1.0f && std::fabs(sc.pt_size - base_fs) > 0.5f) {
                            has_style_diff = true;
                        }
                        if (std::abs(static_cast<int>(sc.r) - static_cast<int>(base_r)) > 2 ||
                            std::abs(static_cast<int>(sc.g) - static_cast<int>(base_g)) > 2 ||
                            std::abs(static_cast<int>(sc.b) - static_cast<int>(base_b)) > 2) {
                            has_style_diff = true;
                        }
                    }
                    chars.push_back(sc);
                }
                if (!has_sprite && has_style_diff && !chars.empty()) {
                    std::string styled;
                    styled.reserve(chars.size() * 8u);
                    bool color_open = false;
                    uint8_t cur_r = base_r, cur_g = base_g, cur_b = base_b;
                    bool size_open = false;
                    float cur_pt = base_fs;
                    uint8_t cur_a = 255u;
                    for (size_t ci = 0; ci < chars.size(); ++ci) {
                        const auto& sc = chars[ci];
                        if (sc.u16 == 0u || sc.u16 == '\r') continue;
                        const bool is_ws = (sc.u16 == ' ' || sc.u16 == '\t' || sc.u16 == '\n');
                        if (!is_ws && sc.visible) {
                            const bool want_col =
                                (std::abs(static_cast<int>(sc.r) - static_cast<int>(base_r)) > 2 ||
                                 std::abs(static_cast<int>(sc.g) - static_cast<int>(base_g)) > 2 ||
                                 std::abs(static_cast<int>(sc.b) - static_cast<int>(base_b)) > 2);
                            if (want_col) {
                                if (!color_open || sc.r != cur_r || sc.g != cur_g ||
                                    sc.b != cur_b) {
                                    if (color_open) styled += "</color>";
                                    char ctag[24];
                                    std::snprintf(ctag, sizeof(ctag), "<color=#%02X%02X%02X>",
                                                  sc.r, sc.g, sc.b);
                                    styled += ctag;
                                    color_open = true;
                                    cur_r = sc.r;
                                    cur_g = sc.g;
                                    cur_b = sc.b;
                                }
                            } else if (color_open) {
                                styled += "</color>";
                                color_open = false;
                                cur_r = base_r;
                                cur_g = base_g;
                                cur_b = base_b;
                            }
                            const bool want_size =
                                (sc.pt_size > 1.0f && std::fabs(sc.pt_size - base_fs) > 0.5f);
                            if (want_size) {
                                if (!size_open || std::fabs(sc.pt_size - cur_pt) > 0.5f) {
                                    if (size_open) styled += "</size>";
                                    char stag[32];
                                    std::snprintf(stag, sizeof(stag), "<size=%.1f>", sc.pt_size);
                                    styled += stag;
                                    size_open = true;
                                    cur_pt = sc.pt_size;
                                }
                            } else if (size_open) {
                                styled += "</size>";
                                size_open = false;
                                cur_pt = base_fs;
                            }
                            if (sc.a != cur_a) {
                                char atag[20];
                                std::snprintf(atag, sizeof(atag), "<alpha=#%02X>", sc.a);
                                styled += atag;
                                cur_a = sc.a;
                            }
                        }
                        uint32_t cp = sc.u16;
                        if (cp >= 0xD800u && cp <= 0xDBFFu && ci + 1u < chars.size()) {
                            const uint32_t lo = chars[ci + 1u].u16;
                            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                                ++ci;
                            }
                        }
                        append_codepoint_utf8(styled, cp);
                    }
                    if (size_open) styled += "</size>";
                    if (color_open) styled += "</color>";
                    return styled;
                }
            }
        }
    }
    if (max_vis > 0 && max_vis < 99999) {
        // Count visible Unicode code points while skipping rich-text <...> tags.
        int32_t seen = 0;
        size_t i = 0;
        const size_t n = text.size();
        std::string out;
        out.reserve(n);
        while (i < n) {
            if (text[i] == '<') {
                const size_t gt = text.find('>', i + 1);
                if (gt != std::string::npos) {
                    // Preserve tags emitted before the cutoff and trailing closing tags.
                    if (seen < max_vis || (i + 1 < n && text[i + 1] == '/')) {
                        out.append(text, i, gt - i + 1);
                    }
                    i = gt + 1;
                    continue;
                }
            }
            const unsigned char c = static_cast<unsigned char>(text[i]);
            size_t adv = 1;
            if ((c & 0xE0u) == 0xC0u) adv = 2;
            else if ((c & 0xF0u) == 0xE0u) adv = 3;
            else if ((c & 0xF8u) == 0xF0u) adv = 4;
            if (i + adv > n) adv = n - i;
            if (seen < max_vis) {
                out.append(text, i, adv);
                ++seen;
            }
            i += adv;
        }
        return out;
    }
    return text;
}

float UnityObjectBridge::read_live_ui_font_size(proscenia_script_host_t* host,
                                                const NativeAssetObject& comp) const {
    if (comp.ui_font_size > 1.0f) return comp.ui_font_size;
    if (host && host->vtable && comp.gc_handle != PROSCENIA_VM_HANDLE_NULL &&
        host->vtable->resolve_handle && host->vtable->get_object_class &&
        host->vtable->find_method && host->vtable->invoke_method) {
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_fs = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
            obj != PROSCENIA_VM_HANDLE_NULL &&
            host->vtable->get_object_class(host, obj, &cls) == PROSCENIA_SCRIPT_OK &&
            host->vtable->find_method(host, cls, "get_fontSize", 0u, &m_fs) == PROSCENIA_SCRIPT_OK) {
            char ebuf[128] = {};
            proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
            proscenia_value_t fv{};
            if (host->vtable->invoke_method(host, m_fs, obj, 0u, nullptr, &fv, &eb) ==
                PROSCENIA_SCRIPT_OK) {
                if (fv.kind == PROSCENIA_VAL_F32 && fv.as.f32 > 1.0f) return fv.as.f32;
                if (fv.kind == PROSCENIA_VAL_I32 && fv.as.i32 > 1) return static_cast<float>(fv.as.i32);
            }
        }
    }
    return 36.0f;
}

int32_t UnityObjectBridge::read_live_ui_alignment(proscenia_script_host_t* host,
                                                  const NativeAssetObject& comp) const {
    if (comp.ui_text_alignment >= 0) return comp.ui_text_alignment;
    if (host && host->vtable && comp.gc_handle != PROSCENIA_VM_HANDLE_NULL &&
        host->vtable->resolve_handle && host->vtable->get_object_class &&
        host->vtable->find_method && host->vtable->invoke_method) {
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_al = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
            obj != PROSCENIA_VM_HANDLE_NULL &&
            host->vtable->get_object_class(host, obj, &cls) == PROSCENIA_SCRIPT_OK &&
            host->vtable->find_method(host, cls, "get_alignment", 0u, &m_al) == PROSCENIA_SCRIPT_OK) {
            char ebuf[128] = {};
            proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
            proscenia_value_t av{};
            if (host->vtable->invoke_method(host, m_al, obj, 0u, nullptr, &av, &eb) ==
                PROSCENIA_SCRIPT_OK) {
                return av.as.i32;
            }
        }
    }
    return -1;
}

Color UnityObjectBridge::read_live_ui_color(proscenia_script_host_t* host,
                                            const NativeAssetObject& comp, bool is_text,
                                            bool is_tmp) const {
    const Color fallback = is_text ? comp.ui_text_color : comp.ui_color;
    if (!host || !host->vtable || !host->vtable->get_field_bytes ||
        !host->vtable->resolve_handle || comp.gc_handle == PROSCENIA_VM_HANDLE_NULL) {
        return fallback;
    }
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
        obj == PROSCENIA_VM_HANDLE_NULL) {
        return fallback;
    }
    Color out = fallback;
    size_t sz = 0;
    const char* fname = (is_text && is_tmp) ? "m_fontColor" : "m_Color";
    if (host->vtable->get_field_bytes(host, obj, fname, &out, sizeof(out), &sz) ==
            PROSCENIA_SCRIPT_OK &&
        sz == sizeof(out)) {
        return out;
    }
    return fallback;
}

const NativeAssetObject* UnityObjectBridge::read_live_ui_font(
    proscenia_script_host_t* host, const NativeAssetObject& comp) const {
    if (host && host->vtable && host->vtable->resolve_handle && host->vtable->get_field_ptr &&
        comp.gc_handle != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
            obj != PROSCENIA_VM_HANDLE_NULL) {
            void* font_raw = nullptr;
            if (comp.ui_is_tmp) {
                (void)host->vtable->get_field_ptr(host, obj, "m_fontAsset", &font_raw);
            }
            if (!font_raw) {
                void* fd_raw = nullptr;
                if (host->vtable->get_field_ptr(host, obj, "m_FontData", &fd_raw) ==
                        PROSCENIA_SCRIPT_OK &&
                    fd_raw) {
                    (void)host->vtable->get_field_ptr(
                        host, static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(fd_raw)),
                        "m_Font", &font_raw);
                }
            }
            if (font_raw) {
                void* cached = nullptr;
                if (host->vtable->get_field_ptr(
                        host,
                        static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(font_raw)),
                        "m_CachedPtr", &cached) == PROSCENIA_SCRIPT_OK &&
                    cached) {
                    if (const auto* nat = find_native(cached)) return nat;
                }
            }
        }
    }
    return comp.ui_font_asset;
}

const NativeAssetObject* UnityObjectBridge::read_live_ui_sprite(
    proscenia_script_host_t* host, const NativeAssetObject& comp) const {
    if (host && host->vtable && host->vtable->resolve_handle && host->vtable->get_field_ptr &&
        comp.gc_handle != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
            obj != PROSCENIA_VM_HANDLE_NULL) {
            void* sp_raw = nullptr;
            (void)host->vtable->get_field_ptr(host, obj, "m_OverrideSprite", &sp_raw);
            if (!sp_raw) {
                (void)host->vtable->get_field_ptr(host, obj, "m_Sprite", &sp_raw);
            }
            if (sp_raw) {
                void* cached = nullptr;
                if (host->vtable->get_field_ptr(
                        host,
                        static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(sp_raw)),
                        "m_CachedPtr", &cached) == PROSCENIA_SCRIPT_OK &&
                    cached) {
                    if (const auto* nat = find_native(cached)) return nat;
                }
            }
        }
    }
    return comp.ui_sprite;
}

const NativeAssetObject* UnityObjectBridge::read_live_ui_texture(
    proscenia_script_host_t* host, const NativeAssetObject& comp) const {
    if (host && host->vtable && host->vtable->resolve_handle && host->vtable->get_field_ptr &&
        comp.gc_handle != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
            obj != PROSCENIA_VM_HANDLE_NULL) {
            void* tex_raw = nullptr;
            if (host->vtable->get_field_ptr(host, obj, "m_Texture", &tex_raw) == PROSCENIA_SCRIPT_OK &&
                tex_raw) {
                void* cached = nullptr;
                if (host->vtable->get_field_ptr(
                        host,
                        static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(tex_raw)),
                        "m_CachedPtr", &cached) == PROSCENIA_SCRIPT_OK &&
                    cached) {
                    if (const auto* nat = find_native(cached)) return nat;
                }
            }
        }
    }
    return comp.ui_texture;
}

Rect UnityObjectBridge::read_live_ui_uv_rect(proscenia_script_host_t* host,
                                             const NativeAssetObject& comp) const {
    if (host && host->vtable && host->vtable->resolve_handle && host->vtable->get_field_bytes &&
        comp.gc_handle != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
            obj != PROSCENIA_VM_HANDLE_NULL) {
            Rect out = comp.ui_uv_rect;
            size_t sz = 0;
            if (host->vtable->get_field_bytes(host, obj, "m_UVRect", &out, sizeof(out), &sz) ==
                    PROSCENIA_SCRIPT_OK &&
                sz == sizeof(out)) {
                return out;
            }
        }
    }
    return comp.ui_uv_rect;
}

bool UnityObjectBridge::read_live_ui_material_st(proscenia_script_host_t* host,
                                                 const NativeAssetObject& comp, Vec2& out_scale,
                                                 Vec2& out_offset) const {
    out_scale = Vec2{1.0f, 1.0f};
    out_offset = Vec2{0.0f, 0.0f};
    if (!host || !host->vtable || !host->vtable->resolve_handle || !host->vtable->get_field_ptr ||
        comp.gc_handle == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    const auto pit = shader_prop_ids_.find("_MainTex");
    if (pit == shader_prop_ids_.end()) return false;
    const int32_t main_tex_id = pit->second;
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    if (host->vtable->resolve_handle(host, comp.gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
        obj == PROSCENIA_VM_HANDLE_NULL) {
        return false;
    }
    void* mat_raw = nullptr;
    if (host->vtable->get_field_ptr(host, obj, "m_Material", &mat_raw) != PROSCENIA_SCRIPT_OK ||
        !mat_raw) {
        return false;
    }
    void* cached = nullptr;
    if (host->vtable->get_field_ptr(
            host, static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(mat_raw)),
            "m_CachedPtr", &cached) != PROSCENIA_SCRIPT_OK ||
        !cached) {
        return false;
    }
    const auto* mat = find_native(cached);
    if (!mat) return false;
    bool changed = false;
    if (auto sit = material_tex_scales_.find(mat); sit != material_tex_scales_.end()) {
        for (const auto& kv : sit->second) {
            if (kv.first == main_tex_id) {
                out_scale = kv.second;
                changed = true;
                break;
            }
        }
    }
    if (auto oit = material_tex_offsets_.find(mat); oit != material_tex_offsets_.end()) {
        for (const auto& kv : oit->second) {
            if (kv.first == main_tex_id) {
                out_offset = kv.second;
                changed = true;
                break;
            }
        }
    }
    return changed;
}

bool UnityObjectBridge::invoke_behaviour_method(proscenia_script_host_t* host,
                                                const std::string& full_name,
                                                const std::string& method_name,
                                                proscenia_error_buf_t* out_err) {
    if (!host || !host->vtable || !host->vtable->resolve_handle ||
        !host->vtable->get_object_class || !host->vtable->find_method ||
        !host->vtable->invoke_method) {
        return false;
    }
    for (const auto& up : objects_) {
        const auto* nat = up.get();
        if (!nat || nat->class_id != 114 || nat->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
        if (nat->script_full_name != full_name) continue;
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, nat->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
            obj == PROSCENIA_VM_HANDLE_NULL) {
            continue;
        }
        proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->get_object_class(host, obj, &cls) != PROSCENIA_SCRIPT_OK ||
            cls == PROSCENIA_VM_HANDLE_NULL) {
            continue;
        }
        proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, cls, method_name.c_str(), 0u, &m) == PROSCENIA_SCRIPT_OK &&
            m != PROSCENIA_VM_HANDLE_NULL) {
            return host->vtable->invoke_method(host, m, obj, 0u, nullptr, nullptr, out_err) ==
                   PROSCENIA_SCRIPT_OK;
        }
    }
    return false;
}

int32_t UnityObjectBridge::intern_shader_prop_id(std::string_view name) {
    std::string key = name.empty() ? "<empty>" : std::string(name);
    auto [it, inserted] = shader_prop_ids_.emplace(key, next_shader_prop_id_);
    if (inserted) {
        if (shader_prop_names_.size() < static_cast<size_t>(next_shader_prop_id_)) {
            shader_prop_names_.resize(static_cast<size_t>(next_shader_prop_id_));
        }
        shader_prop_names_[static_cast<size_t>(next_shader_prop_id_ - 1)] = std::move(key);
        ++next_shader_prop_id_;
    }
    return it->second;
}

std::string_view UnityObjectBridge::shader_prop_name(int32_t prop_id) const noexcept {
    if (prop_id <= 0 || static_cast<size_t>(prop_id - 1) >= shader_prop_names_.size()) {
        return {};
    }
    return shader_prop_names_[static_cast<size_t>(prop_id - 1)];
}

std::optional<float> UnityObjectBridge::get_material_float(const NativeAssetObject* mat,
                                                           std::string_view name) const noexcept {
    if (!mat) return std::nullopt;
    const auto pit = shader_prop_ids_.find(std::string(name));
    if (pit == shader_prop_ids_.end()) return std::nullopt;
    const auto mit = material_floats_.find(mat);
    if (mit == material_floats_.end()) return std::nullopt;
    for (const auto& kv : mit->second) {
        if (kv.first == pit->second) return kv.second;
    }
    return std::nullopt;
}

std::optional<int32_t> UnityObjectBridge::get_material_int(const NativeAssetObject* mat,
                                                           std::string_view name) const noexcept {
    if (!mat) return std::nullopt;
    const auto pit = shader_prop_ids_.find(std::string(name));
    if (pit == shader_prop_ids_.end()) return std::nullopt;
    if (auto mit = material_ints_.find(mat); mit != material_ints_.end()) {
        for (const auto& kv : mit->second) {
            if (kv.first == pit->second) return kv.second;
        }
    }
    if (auto mft = material_floats_.find(mat); mft != material_floats_.end()) {
        for (const auto& kv : mft->second) {
            if (kv.first == pit->second) return static_cast<int32_t>(std::lround(kv.second));
        }
    }
    return std::nullopt;
}

bool UnityObjectBridge::get_material_tex_st(const NativeAssetObject* mat, std::string_view name,
                                            Vec2& out_scale, Vec2& out_offset) const noexcept {
    out_scale = Vec2{1.0f, 1.0f};
    out_offset = Vec2{0.0f, 0.0f};
    if (!mat) return false;
    const auto pit = shader_prop_ids_.find(std::string(name));
    if (pit == shader_prop_ids_.end()) return false;
    bool found = false;
    if (auto sit = material_tex_scales_.find(mat); sit != material_tex_scales_.end()) {
        for (const auto& kv : sit->second) {
            if (kv.first == pit->second) {
                out_scale = kv.second;
                found = true;
                break;
            }
        }
    }
    if (auto oit = material_tex_offsets_.find(mat); oit != material_tex_offsets_.end()) {
        for (const auto& kv : oit->second) {
            if (kv.first == pit->second) {
                out_offset = kv.second;
                found = true;
                break;
            }
        }
    }
    return found;
}

double UnityObjectBridge::resolve_playable_director_duration(
    proscenia_script_host_t* host, NativeAssetObject* pd) const noexcept {
    if (!pd) return 0.25;
    if (pd->pd_duration > 0.0) return pd->pd_duration;
    // First compute duration directly from parsed TimelineAsset tracks/clips (reliable across
    // all backends even before managed TimelineAsset caches are rebuilt).
    if (pd->pd_playable_asset) {
        if (auto tait = timeline_assets_.find(pd->pd_playable_asset);
            tait != timeline_assets_.end()) {
            const auto& ta = tait->second;
            if (ta.duration_mode == 1 && std::isfinite(ta.fixed_duration) &&
                ta.fixed_duration > 0.001 && ta.fixed_duration < 3600.0) {
                pd->pd_duration = ta.fixed_duration;
                return ta.fixed_duration;
            }
            double max_end = 0.0;
            std::unordered_set<const NativeAssetObject*> visited;
            auto walk_dur = [&](auto&& fn, const NativeAssetObject* track_nat, int depth) -> void {
                if (!track_nat || depth > 16 || !visited.insert(track_nat).second) return;
                auto trit = timeline_tracks_.find(track_nat);
                if (trit == timeline_tracks_.end()) return;
                const auto& tr = trit->second;
                if (is_timeline_track_muted(host, track_nat, tr)) return;
                for (const auto& c : tr.clips) {
                    const double e = c.start + c.duration;
                    if (std::isfinite(e) && e > max_end) max_end = e;
                }
                if (tr.infinite_clip) {
                    if (auto clit = anim_clips_.find(tr.infinite_clip); clit != anim_clips_.end()) {
                        const double len =
                            std::max(0.0, static_cast<double>(clit->second.stop_time -
                                                              clit->second.start_time));
                        const double e = tr.infinite_clip_time_offset + len;
                        if (std::isfinite(e) && e > max_end) max_end = e;
                    }
                }
                for (const auto* child_tr : tr.children) {
                    fn(fn, child_tr, depth + 1);
                }
            };
            for (const auto* root_tr : ta.tracks) {
                walk_dur(walk_dur, root_tr, 0);
            }
            if (std::isfinite(max_end) && max_end > 0.001 && max_end < 3600.0) {
                pd->pd_duration = max_end;
                return max_end;
            }
        }
    }
    if (host && host->vtable && host->vtable->resolve_handle && host->vtable->get_object_class &&
        host->vtable->find_method && host->vtable->invoke_method && pd->pd_playable_asset &&
        pd->pd_playable_asset->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
        proscenia_vm_object_t pa_obj = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_class_t pa_cls = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_dur = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->resolve_handle(host, pd->pd_playable_asset->gc_handle, &pa_obj) ==
                PROSCENIA_SCRIPT_OK &&
            pa_obj != PROSCENIA_VM_HANDLE_NULL &&
            host->vtable->get_object_class(host, pa_obj, &pa_cls) == PROSCENIA_SCRIPT_OK &&
            pa_cls != PROSCENIA_VM_HANDLE_NULL &&
            host->vtable->find_method(host, pa_cls, "get_duration", 0u, &m_dur) ==
                PROSCENIA_SCRIPT_OK &&
            m_dur != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_value_t rv{};
            char ebuf[128] = {};
            proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
            if (host->vtable->invoke_method(host, m_dur, pa_obj, 0u, nullptr, &rv, &eb) ==
                PROSCENIA_SCRIPT_OK) {
                const double d = (rv.kind == PROSCENIA_VAL_F64)
                                     ? rv.as.f64
                                     : (rv.kind == PROSCENIA_VAL_F32 ? static_cast<double>(rv.as.f32)
                                                                     : 0.0);
                if (std::isfinite(d) && d > 0.01 && d < 3600.0) {
                    pd->pd_duration = d;
                    return d;
                }
            }
        }
    }
    return 0.25;
}

std::optional<Color> UnityObjectBridge::get_material_color(const NativeAssetObject* mat,
                                                           std::string_view name) const noexcept {
    if (!mat) return std::nullopt;
    const auto pit = shader_prop_ids_.find(std::string(name));
    if (pit == shader_prop_ids_.end()) return std::nullopt;
    const auto mit = material_colors_.find(mat);
    if (mit == material_colors_.end()) return std::nullopt;
    for (const auto& kv : mit->second) {
        if (kv.first == pit->second) return kv.second;
    }
    return std::nullopt;
}

const NativeAssetObject* UnityObjectBridge::get_material_texture(
    const NativeAssetObject* mat, std::string_view name) const noexcept {
    if (!mat) return nullptr;
    const auto pit = shader_prop_ids_.find(std::string(name));
    if (pit == shader_prop_ids_.end()) return nullptr;
    const auto mit = material_textures_.find(mat);
    if (mit == material_textures_.end()) return nullptr;
    for (const auto& kv : mit->second) {
        if (kv.first == pit->second) return kv.second;
    }
    return nullptr;
}

std::string UnityObjectBridge::format_material_props(const NativeAssetObject* mat) const {
    if (!mat) return "{}";
    std::string out = "{";
    bool first = true;
    auto sep = [&]() {
        if (!first) out += ",";
        first = false;
    };
    if (auto it = material_ints_.find(mat); it != material_ints_.end()) {
        for (const auto& [pid, v] : it->second) {
            sep();
            out += std::string(shader_prop_name(pid)) + "=" + std::to_string(v) + "i";
        }
    }
    if (auto it = material_floats_.find(mat); it != material_floats_.end()) {
        for (const auto& [pid, v] : it->second) {
            sep();
            out += std::string(shader_prop_name(pid)) + "=" + std::to_string(v);
        }
    }
    if (auto it = material_colors_.find(mat); it != material_colors_.end()) {
        for (const auto& [pid, c] : it->second) {
            sep();
            char buf[96];
            std::snprintf(buf, sizeof(buf), "(%.2f,%.2f,%.2f,%.2f)", c.r, c.g, c.b, c.a);
            out += std::string(shader_prop_name(pid)) + "=" + buf;
        }
    }
    if (auto it = material_textures_.find(mat); it != material_textures_.end()) {
        for (const auto& [pid, t] : it->second) {
            sep();
            out += std::string(shader_prop_name(pid)) + "=\"" + (t ? t->name_utf8 : "") + "\"";
        }
    }
    out += "}";
    return out;
}

const UnityObjectBridge::NativeMeshData* UnityObjectBridge::get_mesh_data(
    const NativeAssetObject* mesh) const noexcept {
    if (!mesh) return nullptr;
    auto it = meshes_.find(mesh);
    return (it != meshes_.end()) ? &it->second : nullptr;
}

const NativeAssetObject* UnityObjectBridge::find_mesh_filter_mesh(
    const NativeAssetObject* go) const noexcept {
    if (!go) return nullptr;
    for (const auto* c : go->components) {
        if (c && c->class_id == 33 && c->mesh_filter_mesh) {
            return c->mesh_filter_mesh;
        }
    }
    return nullptr;
}

const NativeAssetObject* UnityObjectBridge::get_renderer_material(
    const NativeAssetObject* rend) const noexcept {
    if (!rend || rend->renderer_materials.empty()) return nullptr;
    return rend->renderer_materials[0];
}

std::optional<float> UnityObjectBridge::get_renderer_float(const NativeAssetObject* rend,
                                                           std::string_view name) const noexcept {
    if (!rend) return std::nullopt;
    if (auto pit = shader_prop_ids_.find(std::string(name)); pit != shader_prop_ids_.end()) {
        if (auto mit = renderer_mpbs_.find(rend); mit != renderer_mpbs_.end()) {
            for (const auto& kv : mit->second.floats) {
                if (kv.first == pit->second) return kv.second;
            }
        }
    }
    return get_material_float(get_renderer_material(rend), name);
}

std::optional<Color> UnityObjectBridge::get_renderer_color(const NativeAssetObject* rend,
                                                           std::string_view name) const noexcept {
    if (!rend) return std::nullopt;
    if (auto pit = shader_prop_ids_.find(std::string(name)); pit != shader_prop_ids_.end()) {
        if (auto mit = renderer_mpbs_.find(rend); mit != renderer_mpbs_.end()) {
            for (const auto& kv : mit->second.colors) {
                if (kv.first == pit->second) return kv.second;
            }
        }
    }
    return get_material_color(get_renderer_material(rend), name);
}

const NativeAssetObject* UnityObjectBridge::get_renderer_texture(
    const NativeAssetObject* rend, std::string_view name) const noexcept {
    if (!rend) return nullptr;
    if (auto pit = shader_prop_ids_.find(std::string(name)); pit != shader_prop_ids_.end()) {
        if (auto mit = renderer_mpbs_.find(rend); mit != renderer_mpbs_.end()) {
            for (const auto& kv : mit->second.textures) {
                if (kv.first == pit->second) return kv.second;
            }
        }
    }
    return get_material_texture(get_renderer_material(rend), name);
}


} // namespace proscenia
