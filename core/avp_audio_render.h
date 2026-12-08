/*
 * avp_audio_render.h
 * Copyright (C) 2025 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AVE_AVP_AVP_AUDIO_RENDER_H_H_
#define AVE_AVP_AVP_AUDIO_RENDER_H_H_

#include <memory>
#include <mutex>

#include "avp_render.h"
#include "media/audio/audio_device.h"
#include "media/audio/audio_track.h"
#include "media/foundation/media_frame.h"

namespace ave {
namespace player {

/**
 * @brief Audio renderer implementation that supports both PCM and offload
 * formats. Provides audio sink management, format change detection, and
 * playback rate control.
 */
class AVPAudioRender : public AVPRender {
 public:
  static media::AudioConfig ConvertToAudioConfig(const media::MediaMeta& meta);

  /**
   * @brief Constructs AVPAudioRender with required parameters.
   * @param task_runner_factory Factory for creating task runners.
   * @param avsync_controller Pointer to the AV sync controller.
   * @param audio_device Shared pointer to the audio device for creating audio
   * tracks.
   * @param master_stream Whether this is the master audio stream that updates
   * the clock.
   */
  AVPAudioRender(base::TaskRunnerFactory* task_runner_factory,
                 IAVSyncController* avsync_controller,
                 std::shared_ptr<media::AudioDevice> audio_device,
                 bool master_stream = true,
                 int32_t audio_session_id = 0);

  ~AVPAudioRender() override;

  /**
   * @brief Opens the audio sink with specified configuration.
   *        This should be called during player prepare phase before receiving
   * data.
   * @param config The audio configuration for the sink.
   * @return Status of the operation.
   */
  status_t OpenAudioSink(media::audio_config_t config,
                         std::shared_ptr<media::Message> failure = nullptr);

  /**
   * @brief Closes the audio sink and releases resources.
   */
  void CloseAudioSink();

  /**
   * @brief Checks if the audio sink is ready for playback.
   * @return True if ready, false otherwise.
   */
  bool IsAudioSinkReady(media::AudioConfig* config = nullptr) const;

  /**
   * @brief Sets the playback rate for audio playback.
   * @param rate The playback rate (1.0 = normal speed).
   */
  void SetPlaybackRate(float rate);

  /**
   * @brief Gets the current playback rate.
   * @return The current playback rate.
   */
  float GetPlaybackRate() const {
    std::scoped_lock l(mutex_);
    return playback_rate_;
  }

  /**
   * @brief Starts the audio renderer.
   */
  void Start() override EXCLUDES(mutex_);
  void SuspendForSeek() override EXCLUDES(mutex_);

  /**
   * @brief Stops the audio renderer.
   */
  void Stop() override EXCLUDES(mutex_);

  /**
   * @brief Pauses the audio renderer.
   */
  void Pause() override EXCLUDES(mutex_);

  /**
   * @brief Resumes the audio renderer.
   */
  void Resume() override EXCLUDES(mutex_);

  /**
   * @brief Flushes all pending audio frames.
   */
  void Flush() override EXCLUDES(mutex_);

 protected:
  /**
   * @brief Internal frame rendering method that handles audio data.
   * @param frame The audio frame to render.
   * @param render Whether to actually render the frame.
   * @param consumed Output parameter indicating if the frame was consumed.
   * @return Next frame delay in microseconds.
   */
  uint64_t RenderFrameInternal(std::shared_ptr<media::MediaFrame>& frame,
                               bool& consumed) override REQUIRES(mutex_);

 private:
  /**
   * @brief Creates a new audio track with the current configuration.
   * @return Status of the operation.
   */
  status_t CreateAudioTrack() REQUIRES(mutex_);

  /**
   * @brief Destroys the current audio track.
   */
  void DestroyAudioTrack() REQUIRES(mutex_);

  /**
   * @brief Checks if the audio format has changed and needs track recreation.
   * @param frame The audio frame to check.
   * @return True if format changed, false otherwise.
   */
  bool HasAudioFormatChanged(const std::shared_ptr<media::MediaFrame>& frame)
      REQUIRES(mutex_);

  /**
   * @brief Writes audio data to the audio track.
   * @param frame The audio frame containing data to write.
   * @return Number of bytes written or negative error code.
   */
  ssize_t WriteAudioData(const std::shared_ptr<media::MediaFrame>& frame)
      REQUIRES(mutex_);
  void ReportTunnelAudioError(status_t error) REQUIRES(mutex_);
  std::shared_ptr<media::Message> tunnel_failure_;

  /**
   * @brief Updates the sync controller anchor if this is the master stream.
   * @param frame The audio frame being rendered.
   */
  void UpdateSyncAnchor(const std::shared_ptr<media::MediaFrame>& frame)
      REQUIRES(mutex_);

  /**
   * @brief Checks if the audio track supports playback rate changes.
   * @return True if supported, false otherwise.
   */
  bool SupportsPlaybackRateChange() const REQUIRES(mutex_);

  /**
   * @brief Applies playback rate to the audio track if supported.
   */
  void ApplyPlaybackRate() REQUIRES(mutex_);

  bool IsCompressedOutputLocked() const REQUIRES(mutex_);
  status_t StartAudioTrackLocked(const char* reason) REQUIRES(mutex_);
  void ResetOutputPositionLocked() REQUIRES(mutex_);
  void FlushAudioLocked() REQUIRES(mutex_);
  void MaybeStartCompressedTrackLocked(
      const std::shared_ptr<media::MediaFrame>& frame,
      ssize_t bytes_written,
      size_t requested_size) REQUIRES(mutex_);
  void UpdateCompressedSyncAnchorLocked(int64_t frame_end_pts_us)
      REQUIRES(mutex_);
  void UpdatePcmSyncAnchorLocked(int64_t frame_pts_us,
                                 int64_t frame_end_pts_us,
                                 bool end_of_stream = false) REQUIRES(mutex_);
  bool ReadAudioTimestampLocked(media::AudioTimestamp& timestamp)
      REQUIRES(mutex_);
  void PublishTimestampAnchorLocked(
      media::AudioTimestampQuality previous_quality,
      int64_t heard_pts_us,
      int64_t now_us,
      int64_t end_pts_us) REQUIRES(mutex_);
  void MaybeUpdatePcmSyncAnchorOnStallLocked() REQUIRES(mutex_);
  void MaybeScheduleCompressedPositionPollLocked(uint32_t delay_us = 10000)
      REQUIRES(mutex_);
  void OnCompressedPositionPoll(int32_t generation);

  /**
   * @brief Calculates the delay for the next audio frame based on real playback
   * latency.
   * @return Delay in microseconds for the next audio frame.
   */
  static int64_t CalculateNextAudioFrameDelay() REQUIRES(mutex_);

  std::shared_ptr<media::AudioDevice> audio_device_ GUARDED_BY(mutex_);
  std::shared_ptr<media::AudioTrack> audio_track_ GUARDED_BY(mutex_);
  bool master_stream_ GUARDED_BY(mutex_);
  bool audio_sink_ready_ GUARDED_BY(mutex_);
  float playback_rate_ GUARDED_BY(mutex_);
  std::shared_ptr<media::MediaFrame> cached_frame_ GUARDED_BY(mutex_);

  // Audio format tracking
  media::audio_config_t current_audio_config_ GUARDED_BY(mutex_);
  bool format_initialized_ GUARDED_BY(mutex_);

  // Audio track capabilities
  bool supports_playback_rate_ GUARDED_BY(mutex_);
  bool supports_timestamp_ GUARDED_BY(mutex_);
  bool audio_track_started_ GUARDED_BY(mutex_){false};

  // Statistics
  int64_t total_bytes_written_ GUARDED_BY(mutex_);
  int64_t last_audio_pts_us_ GUARDED_BY(mutex_);
  int64_t last_position_log_time_us_ GUARDED_BY(mutex_){0};
  int64_t last_played_frames_ GUARDED_BY(mutex_){0};
  media::AudioTimestampQuality last_timestamp_quality_ GUARDED_BY(mutex_) =
      media::AudioTimestampQuality::UNKNOWN;

  // PCM write-pacing: prevent PCM sinks that accept data too quickly from
  // racing the clock ahead of real playout. Compressed/offload tracks are
  // anchored from played-frame position instead of write pace.
  int64_t audio_pacing_start_time_us_ GUARDED_BY(mutex_){0};
  int64_t audio_pacing_start_pts_us_ GUARDED_BY(mutex_){0};
  int64_t passthrough_media_start_pts_us_ GUARDED_BY(mutex_){0};
  int64_t passthrough_last_written_end_pts_us_ GUARDED_BY(mutex_){0};
  bool passthrough_media_start_pts_valid_ GUARDED_BY(mutex_){false};
  bool passthrough_position_started_ GUARDED_BY(mutex_){false};
  int32_t passthrough_position_poll_generation_ GUARDED_BY(mutex_){0};
  bool passthrough_position_poll_pending_ GUARDED_BY(mutex_){false};

  // PCM playback position is used only while the sink applies backpressure.
  // Normal writes sample it once; stalled writes sample it at a low frequency
  // so the audio master clock continues to advance without polling overhead.
  int64_t pcm_media_start_pts_us_ GUARDED_BY(mutex_){0};
  int64_t pcm_last_written_end_pts_us_ GUARDED_BY(mutex_){0};
  int64_t pcm_timestamp_wait_start_us_ GUARDED_BY(mutex_){0};
  int64_t pcm_last_position_poll_time_us_ GUARDED_BY(mutex_){0};
  bool pcm_media_start_pts_valid_ GUARDED_BY(mutex_){false};
};

}  // namespace player
}  // namespace ave

#endif /* !AVE_AVP_AVP_AUDIO_RENDER_H_H_ */
