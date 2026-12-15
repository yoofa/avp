/*
 * avplayer.h
 * Copyright (C) 2021 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AVP_AVPLAYER_H
#define AVP_AVPLAYER_H

#include <atomic>
#include <condition_variable>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>
#include "player_state_machine.h"

#include "base/system/ave_export.h"

#include "media/audio/audio_device.h"
#include "media/codec/codec_factory.h"
#include "media/foundation/handler.h"
#include "media/foundation/looper.h"
#include "media/foundation/message.h"

#include "../api/content_source/content_source.h"
#include "../api/player.h"

#include "avp_audio_render.h"
#include "avp_decoder.h"
#include "avp_decoder_factory.h"
#include "avp_video_render.h"
#include "avsync_controller.h"

namespace ave {
namespace player {

using ave::media::AudioDevice;
using ave::media::CodecFactory;
using ave::media::Handler;
using ave::media::Looper;
using ave::media::Message;

class AVPSubtitleDecoder;

AVE_EXPORT class AvPlayer : public Player, public Handler {
 public:
  explicit AvPlayer(
      std::shared_ptr<ContentSourceFactory> content_source_factory,
      std::shared_ptr<base::net::HTTPProvider> http_provider,
      std::shared_ptr<CodecFactory> codec_factory,
      std::shared_ptr<AudioDevice> audio_device,
      bool sync_enabled,
      AudioPassthroughPolicy passthrough_policy,
      bool audio_only,
      TunnelPlaybackConfig tunnel_playback_config = TunnelPlaybackConfig::OFF,
      int32_t audio_session_id = 0,
      std::shared_ptr<AVSyncControllerImpl> clock = nullptr,
      std::vector<std::string> preferred_subtitle_languages = {},
      bool aac_offload_adts_enabled = false);

  ~AvPlayer() override;

  status_t SetListener(std::shared_ptr<Listener> listener) override;
  status_t Init() override;
  status_t SetDataSource(
      const char* url,
      const std::unordered_map<std::string, std::string>& headers) override;
  status_t SetDataSource(int fd, int64_t offset, int64_t length) override;
  status_t SetDataSource(std::shared_ptr<DataSource> data_source) override;
  status_t SetDataSource(std::shared_ptr<ContentSource> source) override;
  status_t SetVideoRender(std::shared_ptr<VideoRender> video_render) override;

  // High-level control similar to ExoPlayer/NuPlayer
  status_t Prepare() override;
  status_t Start()
      override;  // Starts source, instantiates decoders, starts renderers
  status_t Stop()
      override;  // Async stop; posts kWhatStop and returns immediately
  /// Compatibility barrier: waits for the normal asynchronous cleanup
  /// (source quiescent, decoders joined, renderers stopped). Must NOT run on
  /// the player looper thread.
  status_t StopSync() override;
  /// Prepare for destruction: stops and joins the player looper thread from
  /// an external thread. Must be called before the last shared_ptr to this
  /// player is released, to ensure ~AvPlayer() runs on the caller's thread
  /// (not on the looper thread, which would cause a self-join deadlock).
  void Release() override;
  status_t Pause() override;   // Pauses source, decoders, renderers
  status_t Resume() override;  // Resumes decoders and renderers
  status_t SeekTo(int msec, SeekMode mode) override;
  status_t Reset() override;

  // Query methods
  status_t GetDuration(int* msec) override;
  status_t GetCurrentPosition(int* msec) override;
  bool IsPlaying() const override;
  int GetVideoWidth() const override;
  int GetVideoHeight() const override;

  // Playback rate
  status_t SetPlaybackRate(float rate) override;
  float GetPlaybackRate() const override;

  // Volume
  status_t SetVolume(float left_volume, float right_volume) override;

  using State = PlayerState;
  PlayerState GetState() const override { return public_state_.load(); }

  // Returns a reserved track ID, or a negative status. Loading is asynchronous.
  using Player::AddSubtitleSource;
  int32_t AddSubtitleSource(std::string name,
                            std::shared_ptr<DataSource> data,
                            std::shared_ptr<DataSource> companion) override;
  status_t RemoveSubtitleSource(int32_t id) override;
  status_t SetSubtitleOutput(std::shared_ptr<SubtitleOutput> output) override;
  status_t SetSubtitleViewport(SubtitleViewport viewport) override;
  status_t SetSubtitleDelay(int64_t delay_us) override;
  using Player::GetTrackInfo;
  size_t GetTrackCount() const override;
  std::shared_ptr<ave::media::MediaMeta>
  GetTrackInfo(size_t index, bool* selected, int32_t* track_id) const override;
  status_t SelectTrack(size_t index, bool select) override;

 protected:
  // Factory seam for controllable asynchronous lifecycle tests.
  virtual std::shared_ptr<AVPDecoderBase> CreateSessionDecoder(
      bool audio,
      const std::shared_ptr<Message>& notify,
      const std::shared_ptr<AVPRender>& render,
      const std::shared_ptr<MediaMeta>& format,
      AVPDecoderFactory::DecoderType type);

 private:
  enum {
    kWhatCleanupDone = 'clDn',
    kWhatSourceSeekDone = 'skDn',
    kWhatFailure = 'fail',
    kWhatSetDataSource = '=DaS',
    kWhatSetVideoRender = '=Vdr',
    kWhatPrepare = 'prep',
    kWhatStart = 'strt',
    kWhatStop = 'stop',
    kWhatSeek = 'seek',
    kWhatPause = 'paus',
    kWhatResume = 'rsme',
    kWhatReset = 'rset',

    // Source Notify Message
    kWhatSourcePrepared = 'sPre',
    kWhatSourceFlagsChanged = 'sFlg',
    kWhatSourceVideoSizeChanged = 'sVsz',
    kWhatSourceSeekComplete = 'sSkC',
    kWhatSourceBufferingStart = 'sBfS',
    kWhatSourceBufferingUpdate = 'sBfU',
    kWhatSourceBufferingEnd = 'sBfE',
    kWhatSourceCompletion = 'sCmp',
    kWhatSourceError = 'sErr',
    kWhatSourceFetchData = 'sFch',
    kWhatSourceSubtitleTracksChanged = 'sStc',
    kWhatSourceFeedDone = 'sFed',

    kWhatScanSources = 'scan',
    kWhatVideoNotify = 'vidN',
    kWhatAudioNotify = 'audN',
    kWhatSourceNotify = 'srcN',
    kWhatSelectTrack = 'selT',
  };

  // Flush status tracking
  enum FlushStatus {
    NONE,
    FLUSHING_DECODER,
    SHUTTING_DOWN_DECODER,
    FLUSHED,
    SHUT_DOWN
  };

  class SourceNotify;
  bool Dispatch(lifecycle::Event event);
  void Act(lifecycle::Action action);
  State CurrentState() const { return fsm_.Current(); }
  static std::shared_ptr<Message> Command(uint32_t what);
  status_t Submit(const std::shared_ptr<Message>& message);
  void BeginPrepare();
  void BeginCleanup();
  void FinishCleanup();
  void ReplyToWaiters();
  void UpdateOutput(bool playing);
  void BeginSeek(int64_t time_us, SeekMode mode, bool notify = true);
  void ActivatePendingSeek();
  void ContinueSeek();
  void CompleteSeek(status_t error);
  void CompletePlayback();

  /****** action methods ******/
  // Internal state machine style handlers
  void OnStart();
  std::optional<media::AudioConfig> GetTunnelAudioConfig() const;
  void OnPause();
  void OnResume();

  void OnSourceNotify(const std::shared_ptr<Message>& msg);
  void OnDecoderNotify(const std::shared_ptr<Message>& msg);

  void onMessageReceived(const std::shared_ptr<Message>& message) override;

  /****** internal methods ******/
  void PerformSetVideoRender(std::shared_ptr<VideoRender> video_render);
  void PostScanSources();
  status_t InstantiateDecoder(bool audio,
                              std::shared_ptr<AVPDecoderBase>& decoder,
                              const media::AudioConfig* tunnel_audio = nullptr);
  bool AllowsPassthrough(media::audio_format_t encoding) const;
  void PerformDecoderFlush();
  void NotifyDriverSeekComplete();
  void HandleFlushComplete(bool audio);
  void HandleDecoderError(status_t err);
  void FinishFlushIfPossible();
  void FlushDecoder(bool audio);

  //
  std::shared_ptr<Listener> ListenerSnapshot() const;
  // Published value copies; application queries never call ContentSource.
  struct QueryMetadata {
    struct Track {
      std::shared_ptr<MediaMeta> info;
      bool selected;
      int32_t id;
    };
    status_t duration_status = INVALID_OPERATION;
    int64_t duration_us = 0;
    std::vector<Track> tracks;
  };
  void RefreshQueryMetadata();
  void ClearQueryMetadata();
  mutable std::mutex snapshot_mutex_;
  QueryMetadata query_metadata_;
  std::unique_ptr<base::TaskRunnerFactory> task_runner_factory_;
  std::unique_ptr<AVPSubtitleDecoder> subtitles_;
  std::shared_ptr<ContentSourceFactory> content_source_factory_;
  std::shared_ptr<CodecFactory> codec_factory_;
  std::shared_ptr<AudioDevice> audio_device_;
  std::shared_ptr<Looper> player_looper_;
  std::unique_ptr<base::TaskRunner> callback_runner_;

  std::shared_ptr<ContentSource> source_;
  std::shared_ptr<VideoRender> video_render_sink_;

  std::shared_ptr<AVPDecoderBase> audio_decoder_;
  std::shared_ptr<AVPDecoderBase> video_decoder_;
  std::shared_ptr<AVPAudioRender> audio_render_;
  std::shared_ptr<AVPVideoRender> video_render_;
  std::shared_ptr<AVSyncControllerImpl> sync_controller_;

  std::atomic<PlayerState> public_state_{PlayerState::kIdle};
  PlayerStateMachine fsm_;
  std::mutex submission_mutex_;
  std::mutex release_mutex_;
  bool closed_ = false;
  bool initialized_ = false;
  bool released_ = false;
  std::optional<lifecycle::Action> transition_action_;
  std::shared_ptr<Message> command_;
  int64_t session_ = 0;
  std::shared_ptr<SourceNotify> source_notify_;
  int64_t stream_generation_ = 0;
  bool cleanup_active_ = false;
  bool cleanup_finishing_ = false;
  bool output_paused_ = true;
  std::vector<std::shared_ptr<media::ReplyToken>> stop_waiters_;
  struct SeekRequest {
    int64_t time_us;
    SeekMode mode;
    bool notify;
    int64_t started_us = 0;
  };
  std::optional<SeekRequest> pending_seek_;
  std::optional<SeekRequest> active_seek_;
  int64_t seek_generation_ = 0;
  bool source_seek_pending_ = false;

  bool pending_start_with_prepare_async_;
  bool paused_for_buffering_;
  bool sync_enabled_ = true;
  bool aac_offload_adts_enabled_;
  AudioPassthroughPolicy passthrough_policy_ =
      AudioPassthroughPolicy::ALWAYS_PCM;
  const TunnelPlaybackConfig tunnel_playback_config_;
  const int32_t audio_session_id_;
  std::atomic<bool> tunnel_active_ = false;
  bool audio_only_ = false;
  bool configured_audio_only_ = false;
  bool source_started_;
  bool scan_sources_pending_;
  bool audio_eos_;
  bool video_eos_;
  int32_t scan_sources_generation_;
  std::atomic<int> video_width_{0};
  std::atomic<int> video_height_{0};
  std::atomic<float> left_volume_{1.0f};
  std::atomic<float> right_volume_{1.0f};

  FlushStatus flushing_audio_;
  FlushStatus flushing_video_;

  std::weak_ptr<Listener> listener_;
};

}  // namespace player
}  // namespace ave

#endif /* !AVP_AVPLAYER_H */
