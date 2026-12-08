/*
 * avp_audio_render.cc
 * Copyright (C) 2025 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "avp_audio_render.h"

#include <algorithm>
#include <limits>
#include <string>
#include <utility>

#include "base/ave_config.h"
#include "base/checks.h"
#include "base/errors.h"
#include "base/logging.h"
#include "base/time_utils.h"
#include "media/audio/audio_format.h"
#include "media/foundation/media_utils.h"
#include "media/foundation/message.h"
#include "message_def.h"

namespace ave {
namespace player {

namespace {
constexpr int64_t kCompressedStartPrerollUs = 250000;
constexpr int64_t kPcmPositionPollIntervalUs = 20000;
constexpr int64_t kPcmTimestampStartupWaitUs = 1500000;

const char* TimestampQualityName(media::AudioTimestampQuality quality) {
  switch (quality) {
    case media::AudioTimestampQuality::UNKNOWN:
      return "UNKNOWN";
    case media::AudioTimestampQuality::ESTIMATED:
      return "ESTIMATED";
    case media::AudioTimestampQuality::PRECISE:
      return "PRECISE";
  }
  return "UNKNOWN";
}

int64_t GetPlayoutPositionUs(const media::AudioTimestamp& timestamp,
                             int64_t now_us,
                             uint32_t sample_rate) {
  const int64_t position_us = timestamp.framePosition * 1000000LL / sample_rate;
  // Estimated positions already approximate playout at the time of sampling.
  if (timestamp.quality == media::AudioTimestampQuality::ESTIMATED) {
    return position_us;
  }
  return position_us + std::max<int64_t>(0, now_us - timestamp.timeNs / 1000);
}
}  // namespace

AVPAudioRender::AVPAudioRender(base::TaskRunnerFactory* task_runner_factory,
                               IAVSyncController* avsync_controller,
                               std::shared_ptr<media::AudioDevice> audio_device,
                               bool master_stream,
                               int32_t audio_session_id)
    : AVPRender(task_runner_factory, avsync_controller),
      audio_device_(std::move(audio_device)),
      master_stream_(master_stream),
      audio_sink_ready_(false),
      playback_rate_(1.0f),
      format_initialized_(false),
      supports_playback_rate_(false),
      supports_timestamp_(false),
      total_bytes_written_(0),
      last_audio_pts_us_(-1) {
  AVE_CHECK(audio_device_ != nullptr);
  current_audio_config_.audio_session_id = audio_session_id;
  AVE_LOG(LS_VERBOSE) << "AVPAudioRender created, master_stream: "
                      << master_stream;
}

AVPAudioRender::~AVPAudioRender() {
  CloseAudioSink();
}

status_t AVPAudioRender::OpenAudioSink(
    media::audio_config_t config,
    std::shared_ptr<media::Message> failure) {
  std::scoped_lock lock(mutex_);

  AVE_LOG(LS_INFO) << "Opening audio sink with sample_rate: "
                   << config.sample_rate
                   << ", channels: " << static_cast<int>(config.channel_layout)
                   << ", format: " << static_cast<int>(config.format);

  if (config.audio_session_id == 0) {
    config.audio_session_id = current_audio_config_.audio_session_id;
  }
  current_audio_config_ = config;
  format_initialized_ = true;

  // Create audio track
  status_t result = CreateAudioTrack();
  if (result == OK) {
    audio_sink_ready_ = true;
    audio_track_started_ = false;
    if (IsRunningLocked() && !IsPausedLocked()) {
      if (IsCompressedOutputLocked()) {
        AVE_LOG(LS_INFO)
            << "Audio sink opened while renderer already running, deferring "
               "compressed track start until preroll";
      } else {
        status_t start_result =
            StartAudioTrackLocked("audio sink opened while renderer running");
        if (start_result != OK) {
          DestroyAudioTrack();
          audio_sink_ready_ = false;
          format_initialized_ = false;
          return start_result;
        }
      }
    }
    tunnel_failure_ = std::move(failure);
    AVE_LOG(LS_VERBOSE) << "Audio sink opened successfully";
  } else {
    audio_sink_ready_ = false;
    format_initialized_ = false;
    AVE_LOG(LS_ERROR) << "Failed to open audio sink, error: " << result;
  }

  return result;
}

void AVPAudioRender::ReportTunnelAudioError(status_t error) {
  if (auto failure = std::exchange(tunnel_failure_, nullptr)) {
    failure->setInt32(kError, error);
    failure->post();
  }
}

void AVPAudioRender::CloseAudioSink() {
  std::scoped_lock lock(mutex_);
  tunnel_failure_.reset();

  if (audio_sink_ready_) {
    AVE_LOG(LS_VERBOSE) << "Closing audio sink";
    DestroyAudioTrack();
    audio_sink_ready_ = false;
    format_initialized_ = false;
  }
}

bool AVPAudioRender::IsAudioSinkReady(media::AudioConfig* config) const {
  std::scoped_lock lock(mutex_);
  if (!audio_sink_ready_ || !audio_track_ || !audio_track_->ready()) {
    return false;
  }
  if (config) {
    *config = current_audio_config_;
  }
  return true;
}

void AVPAudioRender::SetPlaybackRate(float rate) {
  std::scoped_lock lock(mutex_);

  if (rate <= 0.0f) {
    AVE_LOG(LS_WARNING) << "Invalid playback rate: " << rate;
    return;
  }

  if (playback_rate_ != rate) {
    AVE_LOG(LS_INFO) << "Setting playback rate from " << playback_rate_
                     << " to " << rate;
    playback_rate_ = rate;

    // Apply the new rate if audio track is ready
    if (audio_sink_ready_ && audio_track_) {
      ApplyPlaybackRate();
    }
  }
}

void AVPAudioRender::Start() {
  {
    std::scoped_lock lock(mutex_);

    ResetOutputPositionLocked();
    audio_track_started_ = false;

    if (audio_sink_ready_ && audio_track_) {
      if (IsCompressedOutputLocked()) {
        AVE_LOG(LS_VERBOSE)
            << "Deferring compressed track start until preroll is queued";
      } else {
        StartAudioTrackLocked("renderer start");
      }
    }
  }

  AVPRender::Start();
}

void AVPAudioRender::Stop() {
  {
    std::scoped_lock lock(mutex_);

    // A partial write is cached outside the renderer queue. Discard it
    // before a new timeline can use its PTS as the audio clock origin.
    AVE_LOG_IF(LS_INFO, cached_frame_ &&
                            base::AveConfig::GetInstance().seek_logs_enabled())
        << "Audio stop: discarding partial frame pts_us="
        << cached_frame_->meta()->pts().us_or(-1)
        << " remaining_bytes=" << cached_frame_->size();
    cached_frame_.reset();

    if (audio_track_) {
      ++passthrough_position_poll_generation_;
      passthrough_position_poll_pending_ = false;
      if (audio_track_started_) {
        audio_track_->Pause();
        audio_track_->Flush();
        audio_track_->Stop();
        AVE_LOG(LS_VERBOSE) << "Audio track stopped";
      }
      audio_track_started_ = false;
    }
  }
  AVPRender::Stop();
}

void AVPAudioRender::Pause() {
  {
    std::scoped_lock lock(mutex_);

    if (audio_track_) {
      ++passthrough_position_poll_generation_;
      passthrough_position_poll_pending_ = false;
      audio_track_->Pause();
      AVE_LOG(LS_VERBOSE) << "Audio track paused";
    }
  }
  AVPRender::Pause();
}

void AVPAudioRender::Resume() {
  std::scoped_lock lock(mutex_);
  if (audio_track_ && audio_track_started_) {
    const status_t result = audio_track_->Start();
    AVE_LOG_IF(LS_ERROR, result != OK)
        << "Failed to resume audio track, error: " << result;
    if (result != OK) {
      ReportTunnelAudioError(result);
    }
  }
  ResumeLocked();
  MaybeScheduleCompressedPositionPollLocked();
}

void AVPAudioRender::ResetOutputPositionLocked() {
  audio_pacing_start_time_us_ = 0;
  audio_pacing_start_pts_us_ = 0;
  passthrough_media_start_pts_us_ = 0;
  passthrough_last_written_end_pts_us_ = 0;
  passthrough_media_start_pts_valid_ = false;
  passthrough_position_started_ = false;
  ++passthrough_position_poll_generation_;
  passthrough_position_poll_pending_ = false;
  last_position_log_time_us_ = 0;
  last_played_frames_ = 0;
  pcm_media_start_pts_us_ = 0;
  pcm_last_written_end_pts_us_ = 0;
  pcm_last_position_poll_time_us_ = 0;
  pcm_timestamp_wait_start_us_ = 0;
  pcm_media_start_pts_valid_ = false;
  last_timestamp_quality_ = media::AudioTimestampQuality::UNKNOWN;
}

void AVPAudioRender::FlushAudioLocked() {
  AVE_LOG_IF(LS_INFO, cached_frame_ &&
                          base::AveConfig::GetInstance().seek_logs_enabled())
      << "[ave_seek] Audio flush: discarding partial frame pts_us="
      << cached_frame_->meta()->pts().us_or(-1)
      << " remaining_bytes=" << cached_frame_->size();
  cached_frame_.reset();
  ResetOutputPositionLocked();
  if (audio_track_) {
    audio_track_->Flush();
  }
}

void AVPAudioRender::SuspendForSeek() {
  // Stop the queue without stopping the already paused AudioTrack. In
  // particular, stop() on offload has drain semantics.
  AVPRender::Stop();
  std::scoped_lock lock(mutex_);
  FlushAudioLocked();
}

void AVPAudioRender::Flush() {
  {
    std::scoped_lock lock(mutex_);
    FlushAudioLocked();
  }
  AVPRender::Flush();
}

uint64_t AVPAudioRender::RenderFrameInternal(
    std::shared_ptr<media::MediaFrame>& frame,
    bool& consumed) {
  AVE_LOG(LS_VERBOSE) << "RenderFrameInternal[AUDIO]: enter, "
                      << "frame_size=" << (frame ? frame->size() : 0)
                      << ", format_initialized=" << format_initialized_
                      << ", audio_sink_ready=" << audio_sink_ready_
                      << ", has_audio_track=" << (audio_track_ != nullptr)
                      << ", has_cached=" << (cached_frame_ != nullptr);

  if (!frame || frame->meta()->stream_type() != media::MediaType::AUDIO) {
    AVE_LOG(LS_WARNING) << "Invalid audio frame";
    return 0;
  }

  auto* audio_info = frame->audio_info();
  if (!audio_info) {
    AVE_LOG(LS_WARNING) << "No audio info in frame";
    return 0;
  }

  // Initialize audio track from the first frame if not yet done
  if (!format_initialized_) {
    auto config = ConvertToAudioConfig(*frame->meta());
    config.audio_session_id = current_audio_config_.audio_session_id;
    current_audio_config_ = config;
    AVE_LOG(LS_INFO) << "RenderFrameInternal[AUDIO]: lazy init - sample_rate: "
                     << current_audio_config_.sample_rate << ", channels: "
                     << static_cast<int>(current_audio_config_.channel_layout);
    status_t result = CreateAudioTrack();
    if (result != OK) {
      AVE_LOG(LS_ERROR) << "Failed to create audio track from first frame";
      return 0;
    }
    format_initialized_ = true;
    audio_sink_ready_ = true;
    audio_track_started_ = false;
    if (IsCompressedOutputLocked()) {
      AVE_LOG(LS_INFO)
          << "RenderFrameInternal[AUDIO]: deferring compressed track start "
             "after lazy init";
    } else {
      StartAudioTrackLocked("lazy init");
    }
  }

  if (!audio_sink_ready_ || !audio_track_) {
    AVE_LOG(LS_WARNING) << "Audio sink not ready, dropping frame";
    return 0;
  }

  // Check for format changes
  if (HasAudioFormatChanged(frame)) {
    AVE_LOG(LS_INFO) << "Audio format changed, recreating audio track";
    auto config = ConvertToAudioConfig(*frame->meta());
    config.hw_av_sync = current_audio_config_.hw_av_sync;
    config.audio_session_id = current_audio_config_.audio_session_id;
    DestroyAudioTrack();
    current_audio_config_ = config;
    AVE_LOG(LS_INFO) << "New audio config - sample_rate: "
                     << current_audio_config_.sample_rate << ", channels: "
                     << static_cast<int>(current_audio_config_.channel_layout)
                     << ", format: "
                     << static_cast<int>(current_audio_config_.format);
    status_t result = CreateAudioTrack();
    if (result != OK) {
      AVE_LOG(LS_ERROR) << "Failed to recreate audio track after format change";
      ReportTunnelAudioError(result);
      return 0;
    }
    audio_track_started_ = false;
    if (IsCompressedOutputLocked()) {
      AVE_LOG(LS_INFO)
          << "RenderFrameInternal[AUDIO]: deferring compressed track start "
             "after format change";
    } else {
      StartAudioTrackLocked("format change");
    }
  }

  // Track whether we consumed the incoming frame in this call. Used to
  // correctly revert the consumption if the write fails entirely.
  bool consumed_frame_this_call = false;
  if (!cached_frame_) {
    cached_frame_ = frame;
    consumed = true;
    consumed_frame_this_call = true;
    AVE_LOG(LS_VERBOSE) << "RenderFrameInternal[AUDIO]: consumed new frame, "
                        << "size=" << cached_frame_->size();
  } else {
    consumed = false;
    AVE_LOG(LS_VERBOSE) << "RenderFrameInternal[AUDIO]: retrying cached frame, "
                        << "remaining=" << cached_frame_->size();
  }

  auto frame_to_write = cached_frame_;
  auto* written_audio_info =
      frame_to_write ? frame_to_write->audio_info() : audio_info;
  const size_t requested_size = frame_to_write ? frame_to_write->size() : 0;
  const bool is_compressed = (current_audio_config_.format & 0xFF000000u) != 0;

  if (frame_to_write && frame_to_write->meta()->eos() && requested_size == 0) {
    AVE_LOG(LS_INFO)
        << "RenderFrameInternal[AUDIO]: EOS frame, skipping audio track write";
    if (is_compressed && passthrough_media_start_pts_valid_) {
      StartAudioTrackLocked("compressed end of stream");
    }
    if (master_stream_) {
      UpdateSyncAnchor(frame_to_write);
    }
    cached_frame_.reset();
    consumed = true;
    return 0;
  }

  if (!is_compressed && frame_to_write) {
    static int s_pcm_debug_frames = 0;
    if (s_pcm_debug_frames < 8) {
      const uint8_t* pcm = frame_to_write->data();
      const size_t inspect_bytes =
          requested_size < 256 ? requested_size : static_cast<size_t>(256);
      int nonzero_bytes = 0;
      int sample_sum = 0;
      for (size_t i = 0; i < inspect_bytes; ++i) {
        const int value = static_cast<int>(static_cast<int8_t>(pcm[i]));
        sample_sum += value >= 0 ? value : -value;
        if (pcm[i] != 0) {
          ++nonzero_bytes;
        }
      }
      AVE_LOG(LS_VERBOSE) << "RenderFrameInternal[AUDIO]: pcm probe bytes="
                          << inspect_bytes << " nonzero=" << nonzero_bytes
                          << " abs_sum=" << sample_sum;
      ++s_pcm_debug_frames;
    }
  }

  // Write audio data to track.  Single-shot write with a short timeout so
  // the caller's mutex is not held for a long time.  Partial writes are
  // handled via cached_frame_ and a 0-delay re-schedule.
  // A blocking Java AudioTrack write can wait for an entire hardware buffer
  // (roughly 200 ms on the affected device). While it waits, the audio master
  // clock is capped at the last accepted PCM frame and then jumps forward when
  // the write returns, making otherwise timely video appear late. Use a
  // non-blocking write instead; the existing cached-frame path retries a full
  // sink in 5 ms without holding up clock-anchor updates.
  ssize_t bytes_written = WriteAudioData(frame_to_write);
  if (is_compressed && bytes_written >= 0) {
    MaybeStartCompressedTrackLocked(frame_to_write, bytes_written,
                                    requested_size);
  }
  if (bytes_written > 0) {
    total_bytes_written_ += bytes_written;
    const bool full_frame_written =
        std::cmp_greater_equal(bytes_written, requested_size);

    if (is_compressed && full_frame_written && written_audio_info &&
        written_audio_info->pts.IsFinite()) {
      const int64_t written_duration_us =
          written_audio_info->duration.IsFinite()
              ? written_audio_info->duration.us()
              : 0;
      const int64_t written_end_pts_us =
          written_audio_info->pts.us() + written_duration_us;
      if (written_end_pts_us > passthrough_last_written_end_pts_us_) {
        passthrough_last_written_end_pts_us_ = written_end_pts_us;
      }
    }

    if (is_compressed) {
      MaybeScheduleCompressedPositionPollLocked();
    }

    if (full_frame_written) {
      if (master_stream_) {
        UpdateSyncAnchor(frame_to_write);
      }
      cached_frame_.reset();
    } else {
      auto new_offset =
          cached_frame_->data() - cached_frame_->base() + bytes_written;
      auto new_size = cached_frame_->size() - bytes_written;
      cached_frame_->setRange(new_offset, new_size);
    }
  } else if (bytes_written == 0) {
    // AAudio buffer full or temporarily stalled — write timed out.
    if (consumed_frame_this_call) {
      // We just took this frame from the queue but wrote nothing.
      // Revert the consumption so the frame remains in the queue for retry:
      // release our cached reference (queue still holds it).
      cached_frame_.reset();
      consumed = false;
    }
    // else: cached_frame_ has partial data from a previous write — keep it.
    // The audio hardware can continue draining while no new PCM is accepted.
    // Refresh its position at a bounded rate so the video clock does not
    // remain capped at the previous write's end PTS.
    if (!is_compressed && master_stream_) {
      MaybeUpdatePcmSyncAnchorOnStallLocked();
    }
    // Enable temporarily when debugging audio writes or AV sync.
    // AVE_LOG(LS_INFO) << "RenderFrameInternal[AUDIO]: write stalled, "
    //                  << "consumed_this_call=" << consumed_frame_this_call
    //                  << ", retry in 5ms";
    return 5000;
  } else {
    // Write error — drop the frame to avoid stalling the pipeline
    ReportTunnelAudioError(static_cast<status_t>(bytes_written));
    AVE_LOG(LS_WARNING) << "Audio write error: " << bytes_written
                        << ", dropping frame";
    cached_frame_.reset();
    consumed = true;
    return 0;
  }

  AVE_LOG(LS_VERBOSE) << "RenderFrameInternal[AUDIO]: wrote " << bytes_written
                      << " bytes, total=" << total_bytes_written_
                      << ", cached=" << (cached_frame_ ? "partial" : "done");
  if (!is_compressed && written_audio_info &&
      written_audio_info->pts.IsFinite()) {
    last_audio_pts_us_ = written_audio_info->pts.us();
  }

  // PCM pacing: some sinks accept PCM writes much faster than real playout.
  // Compressed/offload audio uses played-frame position for the audio clock,
  // so pre-roll should drain into the HAL as fast as the sink accepts it.
  if (!is_compressed && !cached_frame_ && written_audio_info &&
      written_audio_info->pts.IsFinite()) {
    int64_t frame_pts_us = written_audio_info->pts.us();
    int64_t frame_duration_us = written_audio_info->duration.IsFinite()
                                    ? written_audio_info->duration.us()
                                    : 0;
    int64_t frame_end_pts_us = frame_pts_us + frame_duration_us;
    int64_t now_us = base::TimeMicros();

    if (audio_pacing_start_time_us_ == 0) {
      audio_pacing_start_time_us_ = now_us;
      audio_pacing_start_pts_us_ = frame_end_pts_us;
    }

    // How far ahead of "expected real-time" are we?
    int64_t expected_pts_us =
        audio_pacing_start_pts_us_ + (now_us - audio_pacing_start_time_us_);
    int64_t ahead_us = frame_end_pts_us - expected_pts_us;

    constexpr int64_t kMaxAheadUs = 80000;  // ~2 audio callbacks at 48 kHz PCM
    if (ahead_us > kMaxAheadUs) {
      int64_t delay_us = ahead_us - kMaxAheadUs;
      AVE_LOG(LS_VERBOSE) << "Audio pacing: ahead=" << ahead_us / 1000
                          << "ms, delaying " << delay_us / 1000 << "ms";
      return static_cast<uint64_t>(delay_us);
    }
  }

  return 0;
}

bool AVPAudioRender::IsCompressedOutputLocked() const {
  return (current_audio_config_.format & 0xFF000000u) != 0;
}

status_t AVPAudioRender::StartAudioTrackLocked(const char* reason) {
  if (!audio_track_) {
    AVE_LOG(LS_ERROR) << "StartAudioTrackLocked: no audio track";
    return INVALID_OPERATION;
  }
  if (audio_track_started_) {
    return OK;
  }
  status_t result = audio_track_->Start();
  if (result == OK) {
    audio_track_started_ = true;
    AVE_LOG(LS_VERBOSE) << "Audio track started: " << reason;
    if (IsCompressedOutputLocked()) {
      MaybeScheduleCompressedPositionPollLocked();
    }
  } else {
    ReportTunnelAudioError(result);
    AVE_LOG(LS_ERROR) << "Failed to start audio track (" << reason
                      << "), error: " << result;
  }
  return result;
}

void AVPAudioRender::MaybeStartCompressedTrackLocked(
    const std::shared_ptr<media::MediaFrame>& frame,
    ssize_t bytes_written,
    size_t requested_size) {
  if (!frame || !audio_track_) {
    return;
  }

  auto* audio_info = frame->audio_info();
  if (!audio_info || !audio_info->pts.IsFinite()) {
    return;
  }

  if (bytes_written > 0 && !passthrough_media_start_pts_valid_) {
    passthrough_media_start_pts_us_ = audio_info->pts.us();
    passthrough_media_start_pts_valid_ = true;
  }
  if (audio_track_started_) {
    return;
  }
  if (bytes_written == 0) {
    StartAudioTrackLocked("compressed sink backpressure");
    return;
  }

  const int64_t frame_duration_us =
      audio_info->duration.IsFinite() ? audio_info->duration.us() : 0;
  int64_t preroll_us = audio_info->pts.us() + frame_duration_us -
                       passthrough_media_start_pts_us_;
  if (preroll_us < 0) {
    preroll_us = 0;
  }

  const bool sink_backpressured = std::cmp_less(bytes_written, requested_size);
  if (!sink_backpressured && preroll_us < kCompressedStartPrerollUs) {
    return;
  }

  if (StartAudioTrackLocked("compressed preroll") == OK) {
    AVE_LOG(LS_INFO) << "Compressed audio track started: preroll_ms="
                     << preroll_us / 1000
                     << " backpressured=" << sink_backpressured;
  }
}

void AVPAudioRender::MaybeScheduleCompressedPositionPollLocked(
    uint32_t delay_us) {
  if (!task_runner_ || !master_stream_ || !audio_track_ ||
      !audio_track_started_ || !IsCompressedOutputLocked() ||
      !passthrough_media_start_pts_valid_ || !IsRunningLocked() ||
      IsPausedLocked() || passthrough_position_poll_pending_) {
    return;
  }

  passthrough_position_poll_pending_ = true;
  const int32_t generation = passthrough_position_poll_generation_;
  task_runner_->PostDelayedTask(
      [this, generation]() { OnCompressedPositionPoll(generation); }, delay_us);
}

void AVPAudioRender::OnCompressedPositionPoll(int32_t generation) {
  std::scoped_lock lock(mutex_);
  if (generation != passthrough_position_poll_generation_) {
    return;
  }
  passthrough_position_poll_pending_ = false;

  if (!master_stream_ || !audio_track_ || !audio_track_started_ ||
      !IsCompressedOutputLocked() || !IsRunningLocked() || IsPausedLocked()) {
    return;
  }

  UpdateCompressedSyncAnchorLocked(passthrough_last_written_end_pts_us_);
  MaybeScheduleCompressedPositionPollLocked(10000);
}

status_t AVPAudioRender::CreateAudioTrack() {
  if (!audio_device_) {
    AVE_LOG(LS_ERROR) << "Audio device not available";
    return UNKNOWN_ERROR;
  }

  AVE_LOG(LS_VERBOSE) << "CreateAudioTrack: creating audio track object";
  audio_track_ = audio_device_->CreateAudioTrack();
  if (!audio_track_) {
    AVE_LOG(LS_ERROR) << "Failed to create audio track";
    return UNKNOWN_ERROR;
  }

  // Open the audio track with current configuration
  AVE_LOG(LS_VERBOSE) << "CreateAudioTrack: calling Open() with sr="
                      << current_audio_config_.sample_rate << " ch="
                      << static_cast<int>(current_audio_config_.channel_layout)
                      << " fmt="
                      << static_cast<int>(current_audio_config_.format);
  status_t result = audio_track_->Open(current_audio_config_);
  AVE_LOG(LS_VERBOSE) << "CreateAudioTrack: Open() returned " << result;
  if (result != OK) {
    AVE_LOG(LS_ERROR) << "Failed to open audio track, error: " << result;
    audio_track_.reset();
    return result;
  }

  // Check capabilities
  supports_playback_rate_ = SupportsPlaybackRateChange();
  supports_timestamp_ = true;  // Assume timestamp support for now

  AVE_LOG(LS_VERBOSE)
      << "Audio track created successfully, supports_playback_rate: "
      << supports_playback_rate_;

  // Remove the FIXME test start: do NOT start the track here.
  // The track will be started by AVPAudioRender::Start() (for pre-opened
  // sinks) or immediately after lazy creation in RenderFrameInternal.

  return OK;
}

void AVPAudioRender::DestroyAudioTrack() {
  if (audio_track_) {
    ++passthrough_position_poll_generation_;
    passthrough_position_poll_pending_ = false;
    audio_track_->Close();
    audio_track_.reset();
    pcm_media_start_pts_valid_ = false;
    pcm_last_written_end_pts_us_ = 0;
    last_timestamp_quality_ = media::AudioTimestampQuality::UNKNOWN;
    AVE_LOG(LS_VERBOSE) << "Audio track destroyed";
  }
}

bool AVPAudioRender::HasAudioFormatChanged(
    const std::shared_ptr<media::MediaFrame>& frame) {
  if (!format_initialized_) {
    return false;
  }

  auto* audio_info = frame->audio_info();
  if (!audio_info) {
    return false;
  }

  // Passthrough (compressed) audio frames may not carry per-sample audio
  // parameters — their sample_rate_hz and channel_layout remain at default
  // uninitialized values.  Skip format-change detection when the frame lacks
  // valid metadata to avoid falsely destroying a working audio track.
  if (audio_info->sample_rate_hz <= 0 ||
      audio_info->channel_layout == media::CHANNEL_LAYOUT_NONE) {
    return false;
  }

  if (current_audio_config_.hw_av_sync && IsCompressedOutputLocked() &&
      audio_info->codec_id == media::CodecId::AVE_CODEC_ID_NONE) {
    // Passthrough packets can omit the codec already specified by the track.
    return false;
  }

  // Check sample rate
  if (std::cmp_not_equal(current_audio_config_.sample_rate,
                         audio_info->sample_rate_hz)) {
    return true;
  }

  // Check channel layout
  if (current_audio_config_.channel_layout != audio_info->channel_layout) {
    return true;
  }
  if (current_audio_config_.hw_av_sync) {
    return current_audio_config_.format !=
           ConvertToAudioConfig(*frame->meta()).format;
  }

  // Check format (simplified check - in real implementation you'd need to map
  // codec to format) For now, we'll assume PCM format for simplicity
  if (audio_info->codec_id != media::CodecId::AVE_CODEC_ID_PCM_S16LE &&
      audio_info->codec_id != media::CodecId::AVE_CODEC_ID_PCM_S16BE &&
      audio_info->codec_id != media::CodecId::AVE_CODEC_ID_PCM_S24LE &&
      audio_info->codec_id != media::CodecId::AVE_CODEC_ID_PCM_S24BE &&
      audio_info->codec_id != media::CodecId::AVE_CODEC_ID_PCM_F32LE &&
      audio_info->codec_id != media::CodecId::AVE_CODEC_ID_PCM_F32BE) {
    // This is an encoded format (AAC, DTS, etc.) - check if we need offload
    if (current_audio_config_.format == media::AUDIO_FORMAT_PCM_16_BIT) {
      return true;  // Need to switch to offload format
    }
  }

  return false;
}

media::audio_config_t AVPAudioRender::ConvertToAudioConfig(
    const media::MediaMeta& meta) {
  media::audio_config_t config = media::DefaultAudioConfig;

  config.sample_rate = meta.sample_rate();
  config.channel_layout = meta.channel_layout();

  // Map codec to audio format
  switch (meta.codec()) {
    case media::CodecId::AVE_CODEC_ID_PCM_S16LE:
    case media::CodecId::AVE_CODEC_ID_PCM_S16BE:
      config.format = media::AUDIO_FORMAT_PCM_16_BIT;
      break;
    case media::CodecId::AVE_CODEC_ID_PCM_S24LE:
    case media::CodecId::AVE_CODEC_ID_PCM_S24BE:
      config.format = media::AUDIO_FORMAT_PCM_24_BIT_PACKED;
      break;
    case media::CodecId::AVE_CODEC_ID_PCM_F32LE:
    case media::CodecId::AVE_CODEC_ID_PCM_F32BE:
      config.format = media::AUDIO_FORMAT_PCM_FLOAT;
      break;
    case media::CodecId::AVE_CODEC_ID_AAC:
      config.format = media::AUDIO_FORMAT_AAC_LC;
      config.offload_info.bit_width = meta.bits_per_sample();
      break;
    case media::CodecId::AVE_CODEC_ID_AC3:
      config.format = media::AUDIO_FORMAT_AC3;
      break;
    case media::CodecId::AVE_CODEC_ID_EAC3:
      config.format = media::AUDIO_FORMAT_E_AC3;
      break;
    case media::CodecId::AVE_CODEC_ID_TRUEHD:
      config.format = media::AUDIO_FORMAT_DOLBY_TRUEHD;
      break;
    case media::CodecId::AVE_CODEC_ID_DTS:
      config.format = media::AUDIO_FORMAT_DTS;
      break;
    default:
      AVE_LOG(LS_WARNING) << "Unsupported codec: "
                          << static_cast<int>(meta.codec())
                          << ", using PCM as fallback";
      config.format = media::AUDIO_FORMAT_PCM_16_BIT;
      break;
  }

  if ((config.format & media::AUDIO_FORMAT_MAIN_MASK) !=
      media::AUDIO_FORMAT_PCM) {
    config.offload_info.format = config.format;
    config.offload_info.sample_rate = config.sample_rate;
    config.offload_info.channel_layout = config.channel_layout;
  }

  // Calculate frame size
  if (config.format == media::AUDIO_FORMAT_PCM_16_BIT) {
    config.frame_size = 2 * ChannelLayoutToChannelCount(
                                config.channel_layout);  // 2 bytes per sample
  } else if (config.format == media::AUDIO_FORMAT_PCM_24_BIT_PACKED) {
    config.frame_size = 3 * ChannelLayoutToChannelCount(
                                config.channel_layout);  // 3 bytes per sample
  } else if (config.format == media::AUDIO_FORMAT_PCM_FLOAT) {
    config.frame_size = 4 * ChannelLayoutToChannelCount(
                                config.channel_layout);  // 4 bytes per sample
  }
  return config;
}

ssize_t AVPAudioRender::WriteAudioData(
    const std::shared_ptr<media::MediaFrame>& frame) {
  std::shared_ptr<media::AudioTrack> track = audio_track_;
  if (!track || !track->ready()) {
    AVE_LOG(LS_WARNING) << "Audio track not ready";
    return -1;
  }

  const uint8_t* data = frame->data();
  size_t size = frame->size();

  if (!data || size == 0) {
    AVE_LOG(LS_WARNING) << "Invalid audio data";
    return -1;
  }

  // The queue entry and cached frame remain in use until this write is
  // committed. Serialize the non-blocking write with stop and flush.
  if (current_audio_config_.hw_av_sync) {
    const auto pts = frame->meta()->pts();
    if (!pts.IsFinite() ||
        pts.us() < std::numeric_limits<int64_t>::min() / 1000 ||
        pts.us() > std::numeric_limits<int64_t>::max() / 1000) {
      return BAD_VALUE;
    }
    return track->Write(data, size, false, pts.us() * 1000);
  }
  const ssize_t bytes_written = track->Write(data, size, false);

  AVE_LOG(LS_VERBOSE) << "WriteAudioData: requested=" << size
                      << " written=" << bytes_written;

  if (bytes_written < 0) {
    AVE_LOG(LS_WARNING) << "Audio track write failed: " << bytes_written;
  }

  return bytes_written;
}

void AVPAudioRender::UpdateSyncAnchor(
    const std::shared_ptr<media::MediaFrame>& frame) {
  if (!GetAVSyncController()) {
    return;
  }

  auto* audio_info = frame->audio_info();
  if (!audio_info) {
    return;
  }

  if (!audio_info->pts.IsFinite()) {
    return;
  }

  int64_t frame_pts_us = audio_info->pts.us();
  int64_t frame_duration_us =
      audio_info->duration.IsFinite() ? audio_info->duration.us() : 0;
  const bool is_compressed = (current_audio_config_.format & 0xFF000000u) != 0;
  int64_t frame_end_pts_us = frame_pts_us + frame_duration_us;

  if (is_compressed && !passthrough_media_start_pts_valid_) {
    passthrough_media_start_pts_us_ = frame_pts_us;
    passthrough_media_start_pts_valid_ = true;
  }

  if (is_compressed) {
    UpdateCompressedSyncAnchorLocked(frame_end_pts_us);
    return;
  }

  UpdatePcmSyncAnchorLocked(frame_pts_us, frame_end_pts_us,
                            frame->meta()->eos());
}

bool AVPAudioRender::ReadAudioTimestampLocked(
    media::AudioTimestamp& timestamp) {
  using Quality = media::AudioTimestampQuality;
  const status_t status =
      audio_track_ ? audio_track_->GetTimestamp(&timestamp) : INVALID_OPERATION;
  const bool available = status == OK && timestamp.timeNs > 0 &&
                         timestamp.framePosition >= 0 &&
                         (timestamp.quality == Quality::ESTIMATED ||
                          timestamp.quality == Quality::PRECISE);
  const Quality quality = available ? timestamp.quality : Quality::UNKNOWN;
  if (last_timestamp_quality_ != quality) {
    AVE_LOG_IF(LS_INFO,
               base::AveConfig::GetInstance().render_sync_logs_enabled())
        << "Audio timestamp quality changed: "
        << TimestampQualityName(last_timestamp_quality_) << " -> "
        << TimestampQualityName(quality)
        << " output=" << (IsCompressedOutputLocked() ? "compressed" : "pcm")
        << " frame_position=" << timestamp.framePosition
        << " sample_rate_hz=" << current_audio_config_.sample_rate
        << " timestamp_ns=" << timestamp.timeNs << " sample_age_us="
        << (timestamp.timeNs > 0
                ? std::to_string(base::TimeMicros() - timestamp.timeNs / 1000)
                : "n/a")
        << " reported_quality=" << TimestampQualityName(timestamp.quality)
        << " status=" << status;
    last_timestamp_quality_ = quality;
  }
  return available;
}

void AVPAudioRender::UpdatePcmSyncAnchorLocked(int64_t frame_pts_us,
                                               int64_t frame_end_pts_us,
                                               bool end_of_stream) {
  if (!GetAVSyncController()) {
    return;
  }

  pcm_last_position_poll_time_us_ = base::TimeMicros();
  if (!pcm_media_start_pts_valid_) {
    pcm_media_start_pts_us_ = frame_pts_us;
    pcm_media_start_pts_valid_ = true;
    pcm_timestamp_wait_start_us_ = pcm_last_position_poll_time_us_;
  }
  pcm_last_written_end_pts_us_ =
      std::max(pcm_last_written_end_pts_us_, frame_end_pts_us);

  using Quality = media::AudioTimestampQuality;
  const auto previous_quality = last_timestamp_quality_;
  media::AudioTimestamp timestamp{};
  if (current_audio_config_.sample_rate > 0 &&
      ReadAudioTimestampLocked(timestamp) &&
      (pcm_timestamp_wait_start_us_ == 0 ||
       timestamp.quality == Quality::PRECISE || timestamp.framePosition > 0)) {
    const int64_t now_us = base::TimeMicros();
    const int64_t heard_pts_us =
        std::min(pcm_media_start_pts_us_ +
                     GetPlayoutPositionUs(timestamp, now_us,
                                          current_audio_config_.sample_rate),
                 pcm_last_written_end_pts_us_);
    PublishTimestampAnchorLocked(
        pcm_timestamp_wait_start_us_ != 0 ? Quality::UNKNOWN : previous_quality,
        heard_pts_us, now_us, pcm_last_written_end_pts_us_);
    pcm_timestamp_wait_start_us_ = 0;
    return;
  }

  const int64_t current_sys_time_us = base::TimeMicros();
  // Writes may fill the sink long before it presents any audio.
  if (pcm_timestamp_wait_start_us_ != 0 && !end_of_stream &&
      current_sys_time_us - pcm_timestamp_wait_start_us_ <
          kPcmTimestampStartupWaitUs) {
    return;
  }
  pcm_timestamp_wait_start_us_ = 0;

  int64_t buffer_latency_us =
      audio_track_ ? audio_track_->GetBufferDurationInUs() : 0;

  // Anchor the master clock to what is *currently being heard*, not what was
  // just written.  The original formula (pts, now + latency) was intended to
  // encode "at time now+latency the clock will be pts", but GetMasterClock
  // clamps negative delta to 0, which returns pts immediately — completely
  // defeating the latency compensation and making master_clock == write_pts.
  //
  // Using (pts - latency, now) means: "right now the heard position is
  // pts - latency".  GetMasterClock then advances with real time from that
  // base, so after `latency` seconds the clock correctly reaches `pts`.
  int64_t heard_pts_us = frame_end_pts_us - buffer_latency_us;

  AVE_LOG_IF(LS_INFO, base::AveConfig::GetInstance().render_sync_logs_enabled())
      << "RenderSync audio: frame_pts_us=" << frame_pts_us
      << " frame_end_pts_us=" << frame_end_pts_us
      << " heard_pts_us=" << heard_pts_us
      << " latency_us=" << buffer_latency_us;
  GetAVSyncController()->UpdateAnchor(heard_pts_us, current_sys_time_us,
                                      pcm_last_written_end_pts_us_);
}

void AVPAudioRender::PublishTimestampAnchorLocked(
    media::AudioTimestampQuality previous_quality,
    int64_t heard_pts_us,
    int64_t now_us,
    int64_t end_pts_us) {
  using Quality = media::AudioTimestampQuality;
  if (previous_quality == Quality::UNKNOWN ||
      (previous_quality == Quality::ESTIMATED &&
       last_timestamp_quality_ == Quality::PRECISE)) {
    GetAVSyncController()->Reanchor(heard_pts_us, now_us, end_pts_us);
  } else {
    GetAVSyncController()->UpdateAnchor(heard_pts_us, now_us, end_pts_us);
  }
}

void AVPAudioRender::MaybeUpdatePcmSyncAnchorOnStallLocked() {
  if (!audio_track_ || !pcm_media_start_pts_valid_ ||
      pcm_last_written_end_pts_us_ <= pcm_media_start_pts_us_) {
    return;
  }

  const int64_t now_us = base::TimeMicros();
  if (now_us - pcm_last_position_poll_time_us_ < kPcmPositionPollIntervalUs) {
    return;
  }

  UpdatePcmSyncAnchorLocked(pcm_media_start_pts_us_,
                            pcm_last_written_end_pts_us_);
}

void AVPAudioRender::UpdateCompressedSyncAnchorLocked(
    int64_t frame_end_pts_us) {
  if (!GetAVSyncController() || !audio_track_ ||
      current_audio_config_.sample_rate <= 0) {
    return;
  }

  if (frame_end_pts_us > passthrough_last_written_end_pts_us_) {
    passthrough_last_written_end_pts_us_ = frame_end_pts_us;
  } else {
    frame_end_pts_us = passthrough_last_written_end_pts_us_;
  }

  const auto previous_quality = last_timestamp_quality_;
  media::AudioTimestamp ts{};
  const bool have_position = ReadAudioTimestampLocked(ts);
  const int64_t current_sys_time_us = base::TimeMicros();

  if ((!have_position || ts.framePosition == 0) &&
      !passthrough_position_started_) {
    if (last_position_log_time_us_ == 0 ||
        current_sys_time_us - last_position_log_time_us_ >= 500000) {
      AVE_LOG_IF(LS_VERBOSE,
                 base::AveConfig::GetInstance().render_sync_logs_enabled())
          << "Offload position: waiting for playout start"
          << " start_pts_ms="
          << (passthrough_media_start_pts_valid_
                  ? passthrough_media_start_pts_us_ / 1000
                  : -1)
          << " played_frames=0";
      last_position_log_time_us_ = current_sys_time_us;
    }
    return;
  }

  if (!have_position) {
    return;
  }

  const bool first_position = !passthrough_position_started_;
  passthrough_position_started_ = true;
  const int64_t played_duration_us = GetPlayoutPositionUs(
      ts, current_sys_time_us, current_audio_config_.sample_rate);
  int64_t heard_pts_us =
      passthrough_media_start_pts_valid_
          ? passthrough_media_start_pts_us_ + played_duration_us
          : played_duration_us;
  if (frame_end_pts_us > 0 && heard_pts_us > frame_end_pts_us) {
    heard_pts_us = frame_end_pts_us;
  }

  PublishTimestampAnchorLocked(
      first_position ? media::AudioTimestampQuality::UNKNOWN : previous_quality,
      heard_pts_us, current_sys_time_us, frame_end_pts_us);

  if (last_position_log_time_us_ == 0 ||
      current_sys_time_us - last_position_log_time_us_ >= 500000) {
    if (ts.framePosition < last_played_frames_) {
      AVE_LOG(LS_WARNING) << "Offload position: played_frames="
                          << ts.framePosition
                          << " media_pts_ms=" << heard_pts_us / 1000;
    } else {
      AVE_LOG_IF(LS_VERBOSE,
                 base::AveConfig::GetInstance().render_sync_logs_enabled())
          << "Offload position: played_frames=" << ts.framePosition
          << " media_pts_ms=" << heard_pts_us / 1000;
    }
    last_position_log_time_us_ = current_sys_time_us;
  }
  last_played_frames_ = ts.framePosition;
}

bool AVPAudioRender::SupportsPlaybackRateChange() const {
  // This is a placeholder implementation
  // In a real implementation, you would check the audio track's capabilities
  // or try to set the playback rate and see if it succeeds

  // For now, assume PCM tracks don't support rate changes but offload tracks
  // might
  return current_audio_config_.format != media::AUDIO_FORMAT_PCM_16_BIT &&
         current_audio_config_.format !=
             media::AUDIO_FORMAT_PCM_24_BIT_PACKED &&
         current_audio_config_.format != media::AUDIO_FORMAT_PCM_FLOAT;
}

void AVPAudioRender::ApplyPlaybackRate() {
  if (!supports_playback_rate_ || !audio_track_) {
    AVE_LOG(LS_VERBOSE) << "Playback rate change not supported by audio track";
    return;
  }

  // This is a placeholder implementation
  // In a real implementation, you would call the appropriate method on the
  // audio track to set the playback rate

  AVE_LOG(LS_INFO) << "Applied playback rate: " << playback_rate_
                   << " to audio track";

  // If the audio track doesn't support rate changes, we would need to implement
  // software-based rate changing (e.g., resampling) as a fallback
}

int64_t AVPAudioRender::CalculateNextAudioFrameDelay() {
  // Non-blocking writes are paced by the audio clock and retry path in
  // RenderFrameInternal().
  return 0;
}

}  // namespace player
}  // namespace ave
