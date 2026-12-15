/*
 * avplayer.cc
 * Copyright (C) 2021 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */
#include "avplayer.h"
#include "avp_subtitle_decoder.h"

#include <unistd.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <mutex>
#include <utility>
#include "base/ave_config.h"
#include "base/buffer.h"
#include "base/byte_utils.h"
#include "base/checks.h"
#include "base/errors.h"
#include "base/logging.h"
#include "base/task_util/default_task_runner_factory.h"
#include "base/time_utils.h"
#include "base/unique_fd.h"

#include "media/foundation/media_errors.h"
#include "media/foundation/media_meta.h"
#include "media/foundation/media_utils.h"

#include "media/audio/audio_format.h"
#include "media/codec/codec_id.h"

#include "../content_source/generic_source.h"

#include "message_def.h"

namespace ave {
namespace player {

namespace {
std::shared_ptr<MediaMeta> CopyTrackMetadata(
    const std::shared_ptr<MediaMeta>& format) {
  if (!format) {
    return nullptr;
  }
  auto copy = std::make_shared<MediaMeta>(*format);
  if (auto data = copy->private_data()) {
    copy->SetPrivateData(data->size(), data->data());
  }
  return copy;
}
}  // namespace

AvPlayer::AvPlayer(std::shared_ptr<ContentSourceFactory> content_source_factory,
                   std::shared_ptr<base::net::HTTPProvider> http_provider,
                   std::shared_ptr<CodecFactory> codec_factory,
                   std::shared_ptr<AudioDevice> audio_device,
                   bool sync_enabled,
                   AudioPassthroughPolicy passthrough_policy,
                   bool audio_only,
                   TunnelPlaybackConfig tunnel_playback_config,
                   int32_t audio_session_id,
                   std::shared_ptr<AVSyncControllerImpl> clock,
                   std::vector<std::string> preferred_subtitle_languages,
                   bool aac_offload_adts_enabled)
    : task_runner_factory_(ave::base::CreateDefaultTaskRunnerFactory()),
      content_source_factory_(std::move(content_source_factory)),
      codec_factory_(std::move(codec_factory)),
      audio_device_(std::move(audio_device)),
      player_looper_(std::make_shared<Looper>()),
      fsm_({.act =
                [this](lifecycle::Action action) {
                  transition_action_ = action;
                },
            .has_source = [this] { return source_ != nullptr; }}),
      pending_start_with_prepare_async_(false),
      paused_for_buffering_(false),
      tunnel_playback_config_(tunnel_playback_config),
      audio_session_id_(audio_session_id),
      source_started_(false),
      scan_sources_pending_(false),
      audio_eos_(false),
      video_eos_(false),
      scan_sources_generation_(0),
      flushing_audio_(NONE),
      flushing_video_(NONE) {
  sync_controller_ =
      clock ? std::move(clock) : std::make_shared<AVSyncControllerImpl>();
  sync_enabled_ = sync_enabled;
  passthrough_policy_ = passthrough_policy;
  aac_offload_adts_enabled_ = aac_offload_adts_enabled;
  audio_only_ = audio_only;
  configured_audio_only_ = audio_only;
  subtitles_ = std::make_unique<AVPSubtitleDecoder>(
      *task_runner_factory_, std::move(http_provider),
      [this] {
        return AVPSubtitleDecoder::Playback{
            .target = shared_from_this(),
            .source = source_,
            .state = CurrentState(),
            .clearing = cleanup_active_,
            .seeking = active_seek_.has_value(),
            .advancing = !output_paused_ && !paused_for_buffering_,
            .position_us = sync_controller_->GetPlaybackPosition(),
            .rate = GetPlaybackRate(),
            .listener = ListenerSnapshot()};
      },
      [this](const auto& msg) { return Submit(msg); },
      [this] { RefreshQueryMetadata(); },
      std::move(preferred_subtitle_languages));
  player_looper_->setName("AvPlayer");
  callback_runner_ =
      std::make_unique<base::TaskRunner>(task_runner_factory_->CreateTaskRunner(
          "AvPlayerSource", base::TaskRunnerFactory::Priority::NORMAL));
}

AvPlayer::~AvPlayer() {
  AVE_LOG(LS_VERBOSE) << "~AvPlayer: begin destructor";
  // Safety net: stop renders if StopSync() was not called.
  if (audio_render_) {
    audio_render_->Stop();
  }
  if (video_render_) {
    video_render_->Stop();
  }
  // Stop the player looper. If Release() was already called from an
  // external thread before releasing the last shared_ptr, this
  // is a no-op. If Release() was NOT called (abnormal teardown), this
  // attempt to join the looper thread from the caller's thread might triggerlf,
  // Looper::stop() will detach instead of join to avoid deadlock.
  player_looper_->unregisterHandler(id());
  player_looper_->stop();
  AVE_LOG(LS_VERBOSE) << "~AvPlayer: destructor complete";
}

status_t AvPlayer::SetListener(std::shared_ptr<Listener> listener) {
  std::scoped_lock lock(snapshot_mutex_);
  listener_ = std::move(listener);
  return ave::OK;
}

std::shared_ptr<Player::Listener> AvPlayer::ListenerSnapshot() const {
  std::scoped_lock lock(snapshot_mutex_);
  return listener_.lock();
}
status_t AvPlayer::SetSubtitleDelay(int64_t delay) {
  return subtitles_->SetSubtitleDelay(delay);
}
status_t AvPlayer::SetSubtitleViewport(SubtitleViewport viewport) {
  return subtitles_->SetSubtitleViewport(viewport);
}
status_t AvPlayer::SetSubtitleOutput(std::shared_ptr<SubtitleOutput> output) {
  return subtitles_->SetSubtitleOutput(std::move(output));
}
status_t AvPlayer::RemoveSubtitleSource(int32_t id) {
  return subtitles_->RemoveSubtitleSource(id);
}
int32_t AvPlayer::AddSubtitleSource(std::string name,
                                    std::shared_ptr<DataSource> data,
                                    std::shared_ptr<DataSource> companion) {
  return subtitles_->AddSubtitleSource(std::move(name), std::move(data),
                                       std::move(companion));
}
void AvPlayer::RefreshQueryMetadata() {
  AVE_DCHECK(player_looper_->isCurrentThread());
  QueryMetadata metadata;
  if (source_) {
    metadata.duration_status = source_->GetDuration(&metadata.duration_us);
    const size_t count = source_->GetTrackCount();
    metadata.tracks.reserve(count);
    for (size_t index = 0; index < count; ++index) {
      const auto track = source_->GetTrackInfo(index);
      const bool selected =
          track && (track->stream_type() == MediaType::SUBTITLE
                        ? std::cmp_equal(subtitles_->Selected(), index)
                        : track == source_->GetTrackInfo(track->stream_type()));
      metadata.tracks.push_back({.info = CopyTrackMetadata(track),
                                 .selected = selected,
                                 .id = static_cast<int32_t>(index)});
    }
  }
  subtitles_->ForEachExternalTrack([&](int32_t id, const auto& meta) {
    metadata.tracks.push_back(
        {.info = meta, .selected = subtitles_->Selected() == id, .id = id});
  });
  std::scoped_lock lock(snapshot_mutex_);
  query_metadata_ = std::move(metadata);
}

void AvPlayer::ClearQueryMetadata() {
  std::scoped_lock lock(snapshot_mutex_);
  query_metadata_ = {};
}

status_t AvPlayer::Init() {
  std::scoped_lock lock(submission_mutex_);
  if (closed_) {
    return INVALID_OPERATION;
  }
  if (initialized_) {
    return OK;
  }
  player_looper_->registerHandler(shared_from_this());
  status_t err = player_looper_->start();
  initialized_ = err == OK;
  return err;
}

std::shared_ptr<Message> AvPlayer::Command(uint32_t what) {
  auto msg = std::make_shared<Message>();
  msg->setWhat(what);
  return msg;
}

status_t AvPlayer::Submit(const std::shared_ptr<Message>& message) {
  std::scoped_lock lock(submission_mutex_);
  if (closed_ || !initialized_) {
    return INVALID_OPERATION;
  }
  message->setHandler(shared_from_this());
  return message->post();
}

status_t AvPlayer::SetDataSource(
    const char* url,
    const std::unordered_map<std::string, std::string>& headers) {
  if (!url || !*url) {
    return BAD_VALUE;
  }
  auto msg = Command(kWhatSetDataSource);
  msg->setString("url", url);
  msg->setObject("headers", headers);
  return Submit(msg);
}
status_t AvPlayer::SetDataSource(int fd, int64_t offset, int64_t length) {
  if (fd < 0 || offset < 0 || length < -1) {
    return BAD_VALUE;
  }
  // Duplicate now: the application may close its descriptor after submission.
  auto owned = std::make_shared<base::unique_fd>(dup(fd));
  if (owned->get() < 0) {
    return BAD_VALUE;
  }
  auto msg = Command(kWhatSetDataSource);
  msg->setObject("fd", owned);
  msg->setInt64("offset", offset);
  msg->setInt64("length", length);
  return Submit(msg);
}
status_t AvPlayer::SetDataSource(std::shared_ptr<DataSource> source) {
  if (!source) {
    return BAD_VALUE;
  }
  auto msg = Command(kWhatSetDataSource);
  msg->setObject("data_source", source);
  return Submit(msg);
}
status_t AvPlayer::SetDataSource(std::shared_ptr<ContentSource> source) {
  if (!source) {
    return BAD_VALUE;
  }
  auto msg = Command(kWhatSetDataSource);
  msg->setObject(kContentSource, source);
  return Submit(msg);
}
status_t AvPlayer::SetVideoRender(std::shared_ptr<VideoRender> render) {
  auto msg = Command(kWhatSetVideoRender);
  msg->setObject(kVideoRender, render);
  return Submit(msg);
}
status_t AvPlayer::Prepare() {
  return Submit(Command(kWhatPrepare));
}
status_t AvPlayer::Start() {
  return Submit(Command(kWhatStart));
}
status_t AvPlayer::Pause() {
  return Submit(Command(kWhatPause));
}
status_t AvPlayer::Resume() {
  return Start();
}
status_t AvPlayer::Stop() {
  return Submit(Command(kWhatStop));
}
status_t AvPlayer::Reset() {
  return Submit(Command(kWhatReset));
}
status_t AvPlayer::SeekTo(int msec, SeekMode mode) {
  if (msec < 0) {
    return BAD_VALUE;
  }
  auto msg = Command(kWhatSeek);
  msg->setInt64(kSeekToUs, msec * 1000LL);
  msg->setInt32(kSeekMode, static_cast<int32_t>(mode));
  return Submit(msg);
}
status_t AvPlayer::StopSync() {
  if (player_looper_->isCurrentThread()) {
    return INVALID_OPERATION;
  }
  // Serialize with Release so the looper cannot exit while a waiter is pending.
  std::scoped_lock release_lock(release_mutex_);
  {
    std::scoped_lock lock(submission_mutex_);
    if (closed_ || !initialized_) {
      return INVALID_OPERATION;
    }
  }
  auto msg = std::make_shared<Message>(kWhatStop, shared_from_this());
  std::shared_ptr<Message> response;
  return msg->postAndWaitResponse(response);
}
void AvPlayer::Release() {
  // Listener callbacks run on the Player Looper. Synchronous release from
  // that context is unsupported; callers must hand off to an external owner.
  if (player_looper_->isCurrentThread()) {
    AVE_LOG(LS_ERROR) << "Release must be called from an external thread";
    return;
  }
  std::scoped_lock release_lock(release_mutex_);
  {
    std::scoped_lock lock(submission_mutex_);
    if (released_) {
      return;
    }
    closed_ = true;
  }
  if (initialized_) {
    auto msg = std::make_shared<Message>(kWhatReset, shared_from_this());
    std::shared_ptr<Message> response;
    msg->postAndWaitResponse(response);
    player_looper_->stop();
    player_looper_->unregisterHandler(id());
  }
  subtitles_->Shutdown();
  callback_runner_.reset();
  released_ = true;
}

status_t AvPlayer::GetDuration(int* msec) {
  if (!msec) {
    return BAD_VALUE;
  }
  std::scoped_lock lock(snapshot_mutex_);
  if (query_metadata_.duration_status != OK) {
    return query_metadata_.duration_status;
  }
  *msec = static_cast<int>(query_metadata_.duration_us / 1000);
  return OK;
}

status_t AvPlayer::GetCurrentPosition(int* msec) {
  if (!msec) {
    return ave::BAD_VALUE;
  }
  if (!sync_controller_) {
    *msec = 0;
    return ave::OK;
  }
  int64_t position_us = sync_controller_->GetPlaybackPosition();
  if (position_us < 0) {
    position_us = 0;
  }
  *msec = static_cast<int>(position_us / 1000);
  return ave::OK;
}

bool AvPlayer::IsPlaying() const {
  return GetState() == State::kPlaying;
}

int AvPlayer::GetVideoWidth() const {
  return video_width_;
}

int AvPlayer::GetVideoHeight() const {
  return video_height_;
}

status_t AvPlayer::SetPlaybackRate(float rate) {
  if (!std::isfinite(rate) || rate <= 0.0f) {
    return ave::BAD_VALUE;
  }
  if (tunnel_active_ && rate != 1.0f) {
    return INVALID_OPERATION;
  }
  if (sync_controller_) {
    sync_controller_->SetPlaybackRate(rate);
    Submit(Command(AVPSubtitleDecoder::kSubtitleTick));
  }
  return ave::OK;
}

float AvPlayer::GetPlaybackRate() const {
  if (sync_controller_) {
    return sync_controller_->GetPlaybackRate();
  }
  return 1.0f;
}

status_t AvPlayer::SetVolume(float left_volume, float right_volume) {
  left_volume_ = left_volume;
  right_volume_ = right_volume;
  // TODO(youfa): apply volume to audio_render_ when AudioTrack supports it
  return ave::OK;
}

size_t AvPlayer::GetTrackCount() const {
  std::scoped_lock lock(snapshot_mutex_);
  return query_metadata_.tracks.size();
}

std::shared_ptr<MediaMeta> AvPlayer::GetTrackInfo(size_t index,
                                                  bool* selected,
                                                  int32_t* track_id) const {
  std::scoped_lock lock(snapshot_mutex_);
  if (track_id) {
    *track_id = index < query_metadata_.tracks.size()
                    ? query_metadata_.tracks[index].id
                    : -1;
  }
  if (selected) {
    *selected = index < query_metadata_.tracks.size() &&
                query_metadata_.tracks[index].selected;
  }
  if (index >= query_metadata_.tracks.size()) {
    return nullptr;
  }
  // The public interface returns mutable metadata: never expose the cache.
  return CopyTrackMetadata(query_metadata_.tracks[index].info);
}

status_t AvPlayer::SelectTrack(size_t index, bool select) {
  if (index > INT32_MAX) {
    return BAD_VALUE;
  }
  auto message = Command(kWhatSelectTrack);
  message->setInt64("track_index", static_cast<int64_t>(index));
  message->setInt32("select", select);
  if (player_looper_->isCurrentThread()) {
    auto meta = index < AVPSubtitleDecoder::kExternalTrackBase
                    ? GetTrackInfo(index)
                    : nullptr;
    if (index >= AVPSubtitleDecoder::kExternalTrackBase ||
        (meta && meta->stream_type() == MediaType::SUBTITLE)) {
      return Submit(message);
    }
    return INVALID_OPERATION;
  }
  std::scoped_lock release_lock(release_mutex_);
  {
    std::scoped_lock lock(submission_mutex_);
    if (closed_ || !initialized_) {
      return INVALID_OPERATION;
    }
    message->setHandler(shared_from_this());
  }
  std::shared_ptr<Message> response;
  const status_t err = message->postAndWaitResponse(response);
  if (err != OK) {
    return err;
  }
  status_t result = INVALID_OPERATION;
  if (!response || !response->findInt32(kError, &result)) {
    return UNKNOWN_ERROR;
  }
  return result;
}

///////////////////////////////////////////

void AvPlayer::PerformSetVideoRender(
    std::shared_ptr<VideoRender> video_render) {
  AVE_LOG(LS_DEBUG) << "performSetVideoRender: " << video_render.get();

  if (video_render == nullptr) {
    video_render_sink_ = nullptr;
    if (video_decoder_) {
      video_decoder_->SetVideoRender(nullptr);
    }
    if (video_render_) {
      video_render_->SetSink(nullptr);
    }
    return;
  }

  video_render_sink_ = video_render;

  if (video_decoder_) {
    // Set the new render sink to the existing decoder
    video_decoder_->SetVideoRender(video_render);
  }
  if (video_render_) {
    // If no decoder, just set the render sink
    video_render_->SetSink(video_render_sink_);
  }
}

void AvPlayer::PostScanSources() {
  if (CurrentState() != State::kStarted && CurrentState() != State::kPaused) {
    return;
  }
  if (scan_sources_pending_) {
    return;
  }
  auto msg = std::make_shared<Message>(kWhatScanSources, shared_from_this());
  msg->setInt32(kGeneration, scan_sources_generation_);
  msg->post();
  scan_sources_pending_ = true;
}

std::shared_ptr<AVPDecoderBase> AvPlayer::CreateSessionDecoder(
    bool audio,
    const std::shared_ptr<Message>& notify,
    const std::shared_ptr<AVPRender>& render,
    const std::shared_ptr<MediaMeta>& format,
    AVPDecoderFactory::DecoderType type) {
  return AVPDecoderFactory::CreateDecoder(
      codec_factory_, notify, source_, render, format,
      audio ? nullptr : video_render_sink_, type, aac_offload_adts_enabled_);
}

status_t AvPlayer::InstantiateDecoder(bool audio,
                                      std::shared_ptr<AVPDecoderBase>& decoder,
                                      const media::AudioConfig* tunnel_audio) {
  if (decoder != nullptr) {
    return ave::OK;
  }

  auto format =
      source_->GetTrackInfo(audio ? MediaType::AUDIO : MediaType::VIDEO);

  if (format == nullptr) {
    AVE_LOG(LS_ERROR) << "InstantiateDecoder: no format for "
                      << (audio ? "audio" : "video");
    return ave::UNKNOWN_ERROR;
  }

  std::string mime = format->mime();
  const auto stream_type = format->stream_type();
  const char* stream_tag = media::get_media_type_log_tag(stream_type);
  if (stream_type == MediaType::AUDIO) {
    AVE_LOG(LS_INFO) << stream_tag << " InstantiateDecoder: mime=" << mime
                     << " sample_rate=" << format->sample_rate()
                     << " bitrate=" << format->bitrate();
  } else if (stream_type == MediaType::VIDEO) {
    AVE_LOG(LS_INFO) << stream_tag << " InstantiateDecoder: mime=" << mime
                     << " width=" << format->width()
                     << " height=" << format->height()
                     << " bitrate=" << format->bitrate();
  } else {
    AVE_LOG(LS_INFO) << stream_tag << " InstantiateDecoder: mime=" << mime;
  }

  auto notify = std::make_shared<Message>(
      audio ? kWhatAudioNotify : kWhatVideoNotify, shared_from_this());
  notify->setInt64("session", session_);
  notify->setInt64("stream_generation", stream_generation_);

  auto decoder_type = AVPDecoderFactory::DECODER_NORMAL;
  if (audio) {
    audio_render_ = std::make_shared<AVPAudioRender>(
        task_runner_factory_.get(), sync_controller_.get(), audio_device_, true,
        audio_session_id_);
    if (tunnel_audio) {
      if ((tunnel_audio->format & media::AUDIO_FORMAT_MAIN_MASK) !=
          media::AUDIO_FORMAT_PCM) {
        decoder_type = AVPDecoderFactory::DECODER_PASSTHROUGH;
      }
      auto failure =
          std::make_shared<Message>(kWhatFailure, shared_from_this());
      failure->setInt64("session", session_);
      const auto err = audio_render_->OpenAudioSink(*tunnel_audio, failure);
      if (err != OK) {
        return err;
      }
    } else if (passthrough_policy_ != AudioPassthroughPolicy::ALWAYS_PCM) {
      const auto config = AVPAudioRender::ConvertToAudioConfig(*format);
      decoder_type = AVPDecoderFactory::DetermineDecoderType(
          format,
          AllowsPassthrough(config.format) &&
              audio_device_->IsFormatSupported(config),
          false);
      if (decoder_type == AVPDecoderFactory::DECODER_PASSTHROUGH) {
        const auto err = audio_render_->OpenAudioSink(config);
        if (err != OK) {
          AVE_LOG(LS_WARNING)
              << "Passthrough audio sink open failed, using PCM: " << err;
          decoder_type = AVPDecoderFactory::DECODER_NORMAL;
        }
      }
    }

    decoder =
        CreateSessionDecoder(true, notify, audio_render_, format, decoder_type);
  } else if (tunnel_active_) {
    decoder = std::make_shared<AVPDecoder>(codec_factory_, notify, source_,
                                           nullptr, audio_session_id_);
  } else {
    video_render_ = std::make_shared<AVPVideoRender>(task_runner_factory_.get(),
                                                     sync_controller_.get());
    video_render_->SetSink(video_render_sink_);
    video_render_->SetSyncEnabled(sync_enabled_);
    decoder = CreateSessionDecoder(false, notify, video_render_, format,
                                   AVPDecoderFactory::DECODER_NORMAL);
  }

  if (decoder == nullptr) {
    AVE_LOG(LS_ERROR) << "InstantiateDecoder: failed to create decoder"
                      << " for mime=" << mime;
    return ave::UNKNOWN_ERROR;
  }

  AVE_LOG(LS_VERBOSE) << "InstantiateDecoder: decoder created, initializing...";
  decoder->Init();

  // For video decoders, pass the raw VideoRender sink (e.g.
  // AndroidNativeWindowRender) so that Configure() can extract the
  // ANativeWindow and enable hardware surface rendering. This must be
  // posted before Configure() so the looper processes it first.
  if (!audio && video_render_sink_) {
    AVE_LOG(LS_VERBOSE) << "InstantiateDecoder: setting video render sink on "
                           "decoder: "
                        << video_render_sink_.get();
    decoder->SetVideoRender(video_render_sink_);
  }

  AVE_LOG(LS_VERBOSE) << "InstantiateDecoder: configuring decoder...";
  decoder->Configure(format);
  // Start the renderer BEFORE starting the decoder so that no frames are
  // dropped due to the renderer not being ready.
  //
  // This matters equally for audio and video:
  // - Video: if early frames are dropped the AV clock sees pts values far
  //   ahead of 0, causing ScheduleNextFrame to delay by seconds and freeze.
  // - Audio: audio IS the master AV clock. Dropping early audio frames
  //   anchors the clock at a non-zero offset, permanently desynchronising
  //   the video track.
  //
  // Both the surface (ANativeWindow) and the AudioDevice are already
  // available by the time playback is triggered, so there is no reason to
  // defer renderer start.
  if (audio && audio_render_) {
    AVE_LOG(LS_VERBOSE)
        << "InstantiateDecoder: starting audio render before decoder";
    audio_render_->Start();
  } else if (!audio && video_render_) {
    AVE_LOG(LS_VERBOSE)
        << "InstantiateDecoder: starting video render before decoder";
    video_render_->Start();
  }

  AVE_LOG(LS_VERBOSE) << "InstantiateDecoder: starting decoder...";
  decoder->Start();
  if (CurrentState() != State::kPlaying || paused_for_buffering_ ||
      active_seek_) {
    decoder->PauseAsync();
    if (audio && audio_render_) {
      audio_render_->Pause();
    }
    if (!audio && video_render_) {
      video_render_->Pause();
    }
  }

  AVE_LOG(LS_VERBOSE) << "InstantiateDecoder: decoder started for " << mime;
  return ave::OK;
}

bool AvPlayer::AllowsPassthrough(media::audio_format_t encoding) const {
  if (passthrough_policy_ == AudioPassthroughPolicy::PREFER_PASSTHROUGH) {
    return (encoding & media::AUDIO_FORMAT_MAIN_MASK) !=
           media::AUDIO_FORMAT_PCM;
  }
  return passthrough_policy_ == AudioPassthroughPolicy::AUTO &&
         (encoding == media::AUDIO_FORMAT_AC3 ||
          encoding == media::AUDIO_FORMAT_E_AC3 ||
          encoding == media::AUDIO_FORMAT_DOLBY_TRUEHD ||
          encoding == media::AUDIO_FORMAT_DTS);
}

std::optional<media::AudioConfig> AvPlayer::GetTunnelAudioConfig() const {
  if (tunnel_playback_config_ == TunnelPlaybackConfig::OFF ||
      audio_session_id_ <= 0 || !sync_enabled_ || GetPlaybackRate() != 1.0f ||
      CurrentState() != State::kPlaying || paused_for_buffering_ ||
      audio_only_ || !audio_device_ || !video_render_sink_ || audio_decoder_ ||
      video_decoder_) {
    return std::nullopt;
  }
  const auto audio = source_->GetTrackInfo(MediaType::AUDIO);
  const auto video = source_->GetTrackInfo(MediaType::VIDEO);
  if (!audio || !video ||
      (tunnel_playback_config_ == TunnelPlaybackConfig::AUTO &&
       (video->width() < 1920 || video->height() < 1080))) {
    return std::nullopt;
  }
  const bool force = tunnel_playback_config_ == TunnelPlaybackConfig::FORCE;
  media::CodecConfig video_config;
  video_config.format = video;
  video_config.video_render = video_render_sink_;
  video_config.tunnel_audio_session_id = audio_session_id_;
  if (!codec_factory_ ||
      (!force && !codec_factory_->SupportsTunnel(video_config))) {
    return std::nullopt;
  }

  auto compressed = AVPAudioRender::ConvertToAudioConfig(*audio);
  if (AllowsPassthrough(compressed.format)) {
    compressed.hw_av_sync = true;
    compressed.audio_session_id = audio_session_id_;
    if (force || audio_device_->IsFormatSupported(compressed)) {
      return compressed;
    }
  }

  const auto layout = audio->channel_layout();
  const auto sample_rate = audio->sample_rate();
  if (!force && ((layout != media::CHANNEL_LAYOUT_MONO &&
                  layout != media::CHANNEL_LAYOUT_STEREO) ||
                 (sample_rate != 44100 && sample_rate != 48000))) {
    return std::nullopt;
  }
  media::AudioConfig audio_config{
      .sample_rate = sample_rate,
      .channel_layout = layout,
      .format = media::AUDIO_FORMAT_PCM_16_BIT,
      .offload_info = {},
      .frame_size =
          static_cast<uint32_t>(2 * media::ChannelLayoutToChannelCount(layout)),
      .hw_av_sync = true,
      .audio_session_id = audio_session_id_,
  };
  if (!force && !audio_device_->IsFormatSupported(audio_config)) {
    return std::nullopt;
  }
  return audio_config;
}

void AvPlayer::OnStart() {
  if (!source_started_) {
    source_->Start();
    source_started_ = true;
  }
  audio_eos_ = false;
  video_eos_ = false;
  output_paused_ = false;
  sync_controller_->SetClockType(IAVSyncController::ClockType::kAudio);

  // Instantiate decoders immediately based on current track info (NuPlayer
  // style)
  bool has_audio = (source_->GetTrackInfo(MediaType::AUDIO) != nullptr);
  bool has_video =
      !audio_only_ && (source_->GetTrackInfo(MediaType::VIDEO) != nullptr);

  AVE_LOG(LS_INFO) << "OnStart: has_audio=" << has_audio
                   << ", has_video=" << has_video
                   << ", audio_only=" << audio_only_
                   << ", video_render_sink=" << video_render_sink_.get()
                   << ", audio_device=" << audio_device_.get();

  if (!has_audio) {
    sync_controller_->SetClockType(IAVSyncController::ClockType::kSystem);
  }

  if (!has_audio && !has_video) {
    AVE_LOG(LS_ERROR) << "OnStart: no metadata for either audio or video";
    auto fail = std::make_shared<Message>(kWhatFailure, shared_from_this());
    fail->setInt64("session", session_);
    fail->setInt32(kError, UNKNOWN_ERROR);
    fail->post();
    return;
  }

  const auto tunnel_audio = GetTunnelAudioConfig();
  if (!tunnel_audio && tunnel_playback_config_ == TunnelPlaybackConfig::FORCE) {
    AVE_LOG(LS_ERROR) << "Forced tunnel playback requires audio, video, a "
                         "surface and a valid audio session";
    HandleDecoderError(INVALID_OPERATION);
    return;
  }
  if (tunnel_audio) {
    tunnel_active_ = true;
    AVE_LOG(LS_INFO) << "Tunnel playback selected: audio_session_id="
                     << audio_session_id_;
  }
  if (has_audio && audio_decoder_ == nullptr && audio_device_ != nullptr) {
    AVE_LOG(LS_VERBOSE) << "OnStart: instantiating audio decoder";
    const status_t err = InstantiateDecoder(
        true, audio_decoder_, tunnel_audio ? &*tunnel_audio : nullptr);
    if (err != OK && (tunnel_active_ || err != WOULD_BLOCK)) {
      auto fail = std::make_shared<Message>(kWhatFailure, shared_from_this());
      fail->setInt64("session", session_);
      fail->setInt32(kError, err);
      fail->post();
      return;
    }
  } else if (has_audio) {
    AVE_LOG(LS_WARNING)
        << "OnStart: has audio but skip decoder: audio_decoder_="
        << audio_decoder_.get() << ", audio_device_=" << audio_device_.get();
  }

  if (has_video && video_decoder_ == nullptr && video_render_sink_ != nullptr) {
    AVE_LOG(LS_VERBOSE) << "OnStart: instantiating video decoder";
    status_t err = InstantiateDecoder(false, video_decoder_);
    if (err != ave::OK) {
      if (tunnel_active_ || !has_audio) {
        auto fail = std::make_shared<Message>(kWhatFailure, shared_from_this());
        fail->setInt64("session", session_);
        fail->setInt32(kError, err);
        fail->post();
        return;
      }
      // Video decoder failed (e.g. unsupported codec like Dolby Vision on
      // non-DV hardware). Degrade gracefully to audio-only playback.
      AVE_LOG(LS_WARNING) << "OnStart: video decoder failed (err=" << err
                          << "), falling back to audio-only playback";
      video_decoder_ = nullptr;
      if (video_render_) {
        video_render_->Stop();
        video_render_ = nullptr;
      }
      audio_only_ = true;
    }
  } else if (has_video) {
    AVE_LOG(LS_WARNING)
        << "OnStart: has video but skip decoder: video_decoder_="
        << video_decoder_.get()
        << ", video_render_sink_=" << video_render_sink_.get();
  }

  // Fallback: start renderers here only if they were not already started
  // inside InstantiateDecoder (e.g. when a decoder was already instantiated
  // in a previous call and InstantiateDecoder was skipped this time).
  if (audio_render_ && !audio_render_->IsRunning()) {
    AVE_LOG(LS_INFO) << "OnStart: starting audio render (fallback)";
    audio_render_->Start();
  }
  if (video_render_ && !video_render_->IsRunning()) {
    AVE_LOG(LS_INFO) << "OnStart: starting video render (fallback)";
    video_render_->Start();
  }

  // In case tracks/sinks appear later, keep scanning
  PostScanSources();
  AVE_LOG(LS_VERBOSE) << "OnStart: complete";
}

void AvPlayer::OnPause() {
  if (source_ && !active_seek_) {
    source_->Pause();
  }
  UpdateOutput(false);
}
void AvPlayer::OnResume() {
  if (source_ && !active_seek_) {
    source_->Resume();
  }
  UpdateOutput(true);
}

void AvPlayer::UpdateOutput(bool playing) {
  const bool pause =
      !playing || paused_for_buffering_ || active_seek_.has_value();
  if (pause == output_paused_) {
    return;
  }
  output_paused_ = pause;
  // Decoder Pause must be asynchronous: a decoder can be blocked on a full
  // renderer queue. Renderer pause cannot be followed by a synchronous wait.
  if (pause) {
    if (sync_controller_) {
      sync_controller_->Pause();
    }
    if (audio_decoder_) {
      audio_decoder_->PauseAsync();
    }
    if (video_decoder_) {
      video_decoder_->PauseAsync();
    }
    if (audio_render_) {
      audio_render_->Pause();
    }
    if (video_render_) {
      video_render_->Pause();
    }
  } else {
    if (sync_controller_) {
      sync_controller_->Resume();
    }
    if (audio_render_) {
      audio_render_->Resume();
    }
    if (video_render_) {
      video_render_->Resume();
    }
    if (audio_decoder_) {
      audio_decoder_->Resume();
    }
    if (video_decoder_) {
      video_decoder_->Resume();
    }
  }
  subtitles_->OnClockChanged();
}

void AvPlayer::PerformDecoderFlush() {
  if (audio_decoder_) {
    FlushDecoder(true);
  }
  if (video_decoder_) {
    FlushDecoder(false);
  }
}

void AvPlayer::NotifyDriverSeekComplete() {
  auto listener = ListenerSnapshot();
  if (listener) {
    listener->OnSeekComplete();
  }
}

void AvPlayer::HandleFlushComplete(bool audio) {
  auto& progress = audio ? flushing_audio_ : flushing_video_;
  if (progress == FLUSHING_DECODER) {
    progress = FLUSHED;
    AVE_LOG_IF(LS_INFO, active_seek_ &&
                            base::AveConfig::GetInstance().seek_logs_enabled())
        << media::get_media_type_log_tag(audio ? MediaType::AUDIO
                                               : MediaType::VIDEO)
        << " [ave_seek] Seek decoder flush complete: id=" << seek_generation_;
  }
}

void AvPlayer::FinishFlushIfPossible() {
  if ((flushing_audio_ != NONE && flushing_audio_ != FLUSHED) ||
      (flushing_video_ != NONE && flushing_video_ != FLUSHED)) {
    return;
  }
  flushing_audio_ = flushing_video_ = NONE;
  ContinueSeek();
}

void AvPlayer::FlushDecoder(bool audio) {
  auto& decoder = audio ? audio_decoder_ : video_decoder_;
  if (!decoder) {
    return;
  }
  ++scan_sources_generation_;
  scan_sources_pending_ = false;
  (audio ? flushing_audio_ : flushing_video_) = FLUSHING_DECODER;
  const auto stream_type = audio ? MediaType::AUDIO : MediaType::VIDEO;
  AVE_LOG_IF(LS_INFO, base::AveConfig::GetInstance().seek_logs_enabled())
      << media::get_media_type_log_tag(stream_type)
      << " [ave_seek] Decoder flush queued: id=" << seek_generation_;
  decoder->Flush(seek_generation_, stream_type);
}

class AvPlayer::SourceNotify : public ContentSource::Notify {
 public:
  explicit SourceNotify(std::shared_ptr<Message> prototype)
      : prototype_(std::move(prototype)) {}
  void OnPrepared(status_t err) override;
  void OnFlagsChanged(int32_t flags) override;
  void OnVideoSizeChanged(std::shared_ptr<MediaMeta>& format) override;
  void OnSeekComplete() override;
  void OnBufferingStart() override;
  void OnBufferingUpdate(int percent) override;
  void OnBufferingEnd() override;
  void OnCompletion() override;
  void OnError(status_t error) override;
  void OnFetchData(MediaType type) override;
  void OnSubtitleTracksChanged() override;

 private:
  const std::shared_ptr<Message> prototype_;
};

/********************* ContentSource::Notify Start *********************/
void AvPlayer::SourceNotify::OnPrepared(status_t err) {
  auto msg = prototype_->dup();
  msg->setInt32(kWhat, kWhatSourcePrepared);
  msg->setInt32(kError, err);
  msg->post();
}

void AvPlayer::SourceNotify::OnFlagsChanged(int32_t flags) {
  auto msg = prototype_->dup();
  msg->setInt32(kWhat, kWhatSourceFlagsChanged);
  msg->setInt32(kFlags, flags);
  msg->post();
}

void AvPlayer::SourceNotify::OnVideoSizeChanged(
    std::shared_ptr<MediaMeta>& format) {
  auto msg = prototype_->dup();
  msg->setInt32(kWhat, kWhatSourceVideoSizeChanged);
  msg->setObject(kMediaMeta, format);
  msg->post();
}

void AvPlayer::SourceNotify::OnSeekComplete() {
  auto msg = prototype_->dup();
  msg->setInt32(kWhat, kWhatSourceSeekComplete);
  msg->post();
}

void AvPlayer::SourceNotify::OnBufferingStart() {
  auto msg = prototype_->dup();
  msg->setInt32(kWhat, kWhatSourceBufferingStart);
  msg->post();
}

void AvPlayer::SourceNotify::OnBufferingUpdate(int percent) {
  auto msg = prototype_->dup();
  msg->setInt32(kWhat, kWhatSourceBufferingUpdate);
  msg->setInt32(kPercent, percent);
  msg->post();
}

void AvPlayer::SourceNotify::OnBufferingEnd() {
  auto msg = prototype_->dup();
  msg->setInt32(kWhat, kWhatSourceBufferingEnd);
  msg->post();
}

void AvPlayer::SourceNotify::OnCompletion() {
  auto msg = prototype_->dup();
  msg->setInt32(kWhat, kWhatSourceCompletion);
  msg->post();
}

void AvPlayer::SourceNotify::OnError(status_t error) {
  auto msg = prototype_->dup();
  msg->setInt32(kWhat, kWhatSourceError);
  msg->setInt32(kError, error);
  msg->post();
}

void AvPlayer::SourceNotify::OnFetchData(MediaType stream_type) {
  auto msg = prototype_->dup();
  msg->setInt32(kWhat, kWhatSourceFetchData);
  msg->setInt32(kMediaType, static_cast<int32_t>(stream_type));
  msg->post();
}

void AvPlayer::SourceNotify::OnSubtitleTracksChanged() {
  auto msg = prototype_->dup();
  msg->setInt32(kWhat, kWhatSourceSubtitleTracksChanged);
  msg->post();
}

/********************* ContentSource::Notify End *********************/

bool AvPlayer::Dispatch(lifecycle::Event event) {
  AVE_DCHECK(player_looper_->isCurrentThread());
  transition_action_.reset();
  const bool handled = fsm_.Process(event);
  public_state_.store(fsm_.Current());
  if (transition_action_) {
    const auto action = *transition_action_;
    transition_action_.reset();
    Act(action);
  }
  if (handled) {
    subtitles_->OnClockChanged();
  }
  return handled;
}

void AvPlayer::Act(lifecycle::Action action) {
  using lifecycle::Action;
  switch (action) {
    case Action::kSetSource: {
      if (source_) {
        if (auto listener = ListenerSnapshot()) {
          listener->OnDataSourceSet(INVALID_OPERATION);
        }
        break;
      }
      std::shared_ptr<ContentSource> source;
      std::shared_ptr<DataSource> data;
      std::shared_ptr<base::unique_fd> fd;
      std::string url;
      if (command_->findObject(kContentSource, source)) {
        source_ = source;
      } else if (content_source_factory_) {
        if (command_->findString("url", url)) {
          std::unordered_map<std::string, std::string> headers;
          command_->findObject("headers", headers);
          source_ = content_source_factory_->CreateContentSource(url.c_str(),
                                                                 headers);
        } else if (command_->findObject("fd", fd)) {
          int64_t offset = 0, length = 0;
          command_->findInt64("offset", &offset);
          command_->findInt64("length", &length);
          source_ = content_source_factory_->CreateContentSource(
              fd->get(), offset, length);
        } else if (command_->findObject("data_source", data)) {
          source_ = content_source_factory_->CreateContentSource(data);
        }
      }
      ClearQueryMetadata();
      if (auto listener = ListenerSnapshot()) {
        listener->OnDataSourceSet(source_ ? OK : UNKNOWN_ERROR);
      }
      break;
    }
    case Action::kPrepare:
      BeginPrepare();
      break;
    case Action::kPrepared:
      if (pending_start_with_prepare_async_) {
        auto start = std::make_shared<Message>(kWhatStart, shared_from_this());
        start->setInt64("session", session_);
        start->setInt32("auto_start", 1);
        start->post();
      }
      break;
    case Action::kRememberStart:
      pending_start_with_prepare_async_ = true;
      break;
    case Action::kCancelStart:
      pending_start_with_prepare_async_ = false;
      break;
    case Action::kStart:
      pending_start_with_prepare_async_ = false;
      if (!source_started_) {
        OnStart();
        UpdateOutput(true);
      } else {
        OnResume();
      }
      break;
    case Action::kResume:
      OnResume();
      break;
    case Action::kRestart:
      BeginSeek(0, SEEK_PREVIOUS_SYNC, false);
      break;
    case Action::kPause:
      OnPause();
      break;
    case Action::kSeek: {
      int64_t time = 0;
      int32_t mode = 0;
      command_->findInt64(kSeekToUs, &time);
      command_->findInt32(kSeekMode, &mode);
      if (!source_started_) {
        OnStart();
      }
      BeginSeek(time, static_cast<SeekMode>(mode));
      break;
    }
    case Action::kComplete:
      if (auto listener = ListenerSnapshot()) {
        listener->OnCompletion();
      }
      break;
    case Action::kFailure: {
      pending_start_with_prepare_async_ = false;
      status_t error = UNKNOWN_ERROR;
      command_->findInt32(kError, &error);
      BeginCleanup();
      if (auto listener = ListenerSnapshot()) {
        listener->OnError(error);
      }
      break;
    }
    case Action::kStop:
    case Action::kReset:
      BeginCleanup();
      break;
    case Action::kResetDone:
      if (subtitles_->HasTracks()) {
        subtitles_->ClearSubtitles();
      }
      if (source_) {
        auto retired_source = std::move(source_);
        callback_runner_->PostTask([retired_source] {});
      }
      ClearQueryMetadata();
      video_width_ = 0;
      video_height_ = 0;
      break;
  }
}

void AvPlayer::BeginPrepare() {
  ClearQueryMetadata();
  ++session_;
  audio_only_ = configured_audio_only_;
  stream_generation_ = 0;
  pending_start_with_prepare_async_ = false;
  paused_for_buffering_ = false;
  auto notify =
      std::make_shared<Message>(kWhatSourceNotify, shared_from_this());
  notify->setInt64("session", session_);
  source_notify_ = std::make_shared<SourceNotify>(notify);
  auto source = source_;
  auto proxy = source_notify_;
  callback_runner_->PostTask([source, proxy] {
    source->SetNotify(proxy);
    source->Prepare();
  });
}

void AvPlayer::BeginCleanup() {
  pending_start_with_prepare_async_ = false;
  if (cleanup_active_) {
    return;
  }
  cleanup_active_ = true;
  subtitles_->ClearSubtitles();
  tunnel_active_ = false;
  ClearQueryMetadata();
  ++scan_sources_generation_;
  scan_sources_pending_ = false;
  AVE_LOG_IF(LS_INFO,
             active_seek_ && base::AveConfig::GetInstance().seek_logs_enabled())
      << "[ave_seek] Seek cancelled: id=" << seek_generation_;
  ++seek_generation_;
  active_seek_.reset();
  pending_seek_.reset();
  source_seek_pending_ = false;
  paused_for_buffering_ = false;
  output_paused_ = true;
  if (source_) {
    auto source = source_;
    callback_runner_->PostTask([source] { source->Stop(); });
  }
  if (audio_render_) {
    audio_render_->Stop();
  }
  if (video_render_) {
    video_render_->Stop();
  }
  flushing_audio_ = audio_decoder_ ? SHUTTING_DOWN_DECODER : SHUT_DOWN;
  flushing_video_ = video_decoder_ ? SHUTTING_DOWN_DECODER : SHUT_DOWN;
  if (audio_decoder_) {
    audio_decoder_->Shutdown();
  }
  if (video_decoder_) {
    video_decoder_->Shutdown();
  }
  FinishCleanup();
}

void AvPlayer::FinishCleanup() {
  if (!cleanup_active_ || cleanup_finishing_ || flushing_audio_ != SHUT_DOWN ||
      flushing_video_ != SHUT_DOWN) {
    return;
  }
  cleanup_finishing_ = true;
  auto done = std::make_shared<Message>(kWhatCleanupDone, shared_from_this());
  done->setInt64("session", session_);
  auto audio = audio_decoder_;
  auto video = video_decoder_;
  auto audio_render = audio_render_;
  auto video_render = video_render_;
  callback_runner_->PostTask([audio, video, audio_render, video_render, done] {
    // ShutdownComplete follows OnShutdown. Joining here ensures the last
    // dispatch stack and all queued codec callbacks have also finished.
    if (audio) {
      audio->Join();
    }
    if (video) {
      video->Join();
    }
    if (audio_render) {
      audio_render->Shutdown();
    }
    if (video_render) {
      video_render->Shutdown();
    }
    done->post();
  });
}

void AvPlayer::ReplyToWaiters() {
  for (const auto& reply : stop_waiters_) {
    std::make_shared<Message>()->postReply(reply);
  }
  stop_waiters_.clear();
}

void AvPlayer::BeginSeek(int64_t time_us, SeekMode mode, bool notify) {
  pending_seek_ =
      SeekRequest{.time_us = time_us, .mode = mode, .notify = notify};
  if (active_seek_) {
    return;
  }
  ActivatePendingSeek();
  ++stream_generation_;
  AVE_LOG_IF(LS_INFO, base::AveConfig::GetInstance().seek_logs_enabled())
      << "[ave_seek] Seek flush: id=" << seek_generation_
      << " audio=" << (audio_decoder_ != nullptr)
      << " video=" << (video_decoder_ != nullptr)
      << " playing=" << (CurrentState() == State::kPlaying);
  source_->Pause();
  UpdateOutput(false);
  // Reject old frames and unblock producers before flushing the decoders.
  const bool log_seek = base::AveConfig::GetInstance().seek_logs_enabled();
  const auto suspend = [&](AVPRender& render, MediaType stream_type) {
    const int64_t start_us = log_seek ? base::TimeMicros() : 0;
    render.SuspendForSeek();
    AVE_LOG_IF(LS_INFO, log_seek)
        << media::get_media_type_log_tag(stream_type)
        << " [ave_seek] Renderer flush complete: id=" << seek_generation_
        << " elapsed_us=" << base::TimeMicros() - start_us;
  };
  if (audio_render_) {
    suspend(*audio_render_, MediaType::AUDIO);
  }
  if (video_render_) {
    suspend(*video_render_, MediaType::VIDEO);
  }
  sync_controller_->ResetForSeek(time_us);
  PerformDecoderFlush();
  ContinueSeek();
}

void AvPlayer::ActivatePendingSeek() {
  active_seek_ = pending_seek_;
  pending_seek_.reset();
  ++seek_generation_;
  subtitles_->OnSeek();
  active_seek_->started_us = base::TimeMicros();
  AVE_LOG(LS_INFO) << "[ave_seek] Seek start: id=" << seek_generation_
                   << " target_us=" << active_seek_->time_us
                   << " mode=" << SeekModeToString(active_seek_->mode);
}

void AvPlayer::ContinueSeek() {
  if (!active_seek_ || source_seek_pending_ || cleanup_active_ ||
      flushing_audio_ != NONE || flushing_video_ != NONE) {
    return;
  }
  if (pending_seek_) {
    AVE_LOG_IF(LS_INFO, base::AveConfig::GetInstance().seek_logs_enabled())
        << "[ave_seek] Seek superseded: id=" << seek_generation_;
    // Outputs are still suspended. Only the latest source position matters.
    ActivatePendingSeek();
    sync_controller_->ResetForSeek(active_seek_->time_us);
  }
  source_seek_pending_ = true;
  auto done =
      std::make_shared<Message>(kWhatSourceSeekDone, shared_from_this());
  done->setInt64("session", session_);
  done->setInt64("operation", seek_generation_);
  auto source = source_;
  auto request = *active_seek_;
  AVE_LOG_IF(LS_INFO, base::AveConfig::GetInstance().seek_logs_enabled())
      << "[ave_seek] Seek source queued: id=" << seek_generation_
      << " wait_us=" << base::TimeMicros() - request.started_us;
  const auto seek_id = seek_generation_;
  callback_runner_->PostTask([source, request, done, seek_id] {
    const bool log_seek = base::AveConfig::GetInstance().seek_logs_enabled();
    const int64_t start_us = log_seek ? base::TimeMicros() : 0;
    AVE_LOG_IF(LS_INFO, log_seek)
        << "[ave_seek] Seek source begin: id=" << seek_id
        << " target_us=" << request.time_us;
    const status_t result = source->SeekTo(request.time_us, request.mode);
    AVE_LOG_IF(LS_INFO, log_seek)
        << "[ave_seek] Seek source end: id=" << seek_id << " status=" << result
        << " source_us=" << base::TimeMicros() - start_us;
    done->setInt32(kError, result);
    done->post();
  });
}

void AvPlayer::CompleteSeek(status_t error) {
  source_seek_pending_ = false;
  if (pending_seek_) {
    ContinueSeek();
    return;
  }
  const auto request = *active_seek_;
  active_seek_.reset();
  if (error != OK) {
    AVE_LOG(LS_WARNING) << "[ave_seek] Seek failed: id=" << seek_generation_
                        << " target_us=" << request.time_us
                        << " status=" << error;
    HandleDecoderError(error);
    return;
  }
  RefreshQueryMetadata();
  audio_eos_ = video_eos_ = false;
  sync_controller_->SetClockType(audio_decoder_
                                     ? IAVSyncController::ClockType::kAudio
                                     : IAVSyncController::ClockType::kSystem);
  if (audio_render_) {
    audio_render_->StartPaused();
  }
  if (video_render_) {
    video_render_->StartPaused();
  }
  if (video_render_) {
    video_render_->LogNextSeekFrame(seek_generation_);
  }
  if (audio_render_ &&
      (!video_render_ || base::AveConfig::GetInstance().seek_logs_enabled())) {
    audio_render_->LogNextSeekFrame(seek_generation_);
  }
  AVE_LOG(LS_INFO) << "[ave_seek] Seek complete: id=" << seek_generation_
                   << " target_us=" << request.time_us
                   << " elapsed_us=" << base::TimeMicros() - request.started_us;
  output_paused_ = true;
  if (CurrentState() == State::kPlaying) {
    source_->Resume();
  }
  UpdateOutput(CurrentState() == State::kPlaying);
  if (CurrentState() != State::kPlaying && video_decoder_ && video_render_) {
    source_->Resume();
    std::shared_ptr<Message> presented;
    if (subtitles_->HasOutput()) {
      presented = std::make_shared<Message>(AVPSubtitleDecoder::kSubtitleTick,
                                            shared_from_this());
      presented->setInt64("session", session_);
    }
    video_render_->PreviewOneFrame(std::move(presented));
    video_decoder_->Preview();
  }
  subtitles_->ReadEmbeddedSubtitles();
  subtitles_->OnClockChanged(true);
  if (request.notify) {
    NotifyDriverSeekComplete();
  }
}

void AvPlayer::CompletePlayback() {
  Dispatch(lifecycle::Event::kComplete);
}

void AvPlayer::OnSourceNotify(const std::shared_ptr<Message>& msg) {
  int32_t what = 0;
  AVE_CHECK(msg->findInt32(kWhat, &what));
  switch (what) {
    case kWhatSourcePrepared: {
      if (CurrentState() != State::kPreparing) {
        break;
      }
      status_t err = OK;
      msg->findInt32(kError, &err);
      if (err == OK) {
        subtitles_->SelectDefaultTrack();
        RefreshQueryMetadata();
      }
      Dispatch(err == OK ? lifecycle::Event::kPrepared
                         : lifecycle::Event::kFailure);
      if (auto listener = ListenerSnapshot()) {
        listener->OnPrepared(err);
        if (err == OK && subtitles_->HasExternalTracks()) {
          listener->OnSubtitleTracksChanged();
        }
      }
      break;
    }
    case kWhatSourceFlagsChanged: {
      int32_t flags = 0;
      msg->findInt32(kFlags, &flags);
      AVE_LOG(LS_DEBUG) << "flags changed: " << flags;
      if (CurrentState() != State::kPreparing && !active_seek_) {
        RefreshQueryMetadata();
      }
      break;
    }
    case kWhatSourceVideoSizeChanged: {
      if (CurrentState() != State::kPreparing && !active_seek_) {
        RefreshQueryMetadata();
      }
      std::shared_ptr<MediaMeta> format;
      if (msg->findObject(kMediaMeta, format) && format) {
        video_width_ = format->width();
        video_height_ = format->height();
        auto listener = ListenerSnapshot();
        if (listener) {
          listener->OnVideoSizeChanged(video_width_, video_height_);
        }
      }
      break;
    }
    case kWhatSourceBufferingStart:
    case kWhatSourceBufferingEnd: {
      paused_for_buffering_ = what == kWhatSourceBufferingStart;
      UpdateOutput(CurrentState() == State::kPlaying);
      if (auto listener = ListenerSnapshot()) {
        listener->OnInfo(paused_for_buffering_ ? 701 : 702, 0);
      }
      break;
    }
    case kWhatSourceSeekComplete:
      // SeekTo's return is the source barrier for built-in sources. The
      // worker posts an operation-tagged completion; untagged hints are
      // ignored.
      break;
    case kWhatSourceBufferingUpdate: {
      int32_t percent = 0;
      msg->findInt32(kPercent, &percent);
      auto listener = ListenerSnapshot();
      if (listener) {
        listener->OnBufferingUpdate(percent);
      }
      break;
    }
    case kWhatSourceCompletion:
      // Source exhaustion alone does not imply decoder/render completion.
      if (!audio_decoder_ && !video_decoder_) {
        CompletePlayback();
      }
      break;
    case kWhatSourceError:
      Dispatch(lifecycle::Event::kFailure);
      break;
    case kWhatSourceFeedDone: {
      status_t result = OK;
      msg->findInt32(kError, &result);
      if (!audio_decoder_ && !video_decoder_) {
        if (result == media::ERROR_END_OF_STREAM) {
          CompletePlayback();
        } else if (result != OK && result != WOULD_BLOCK &&
                   result != INVALID_OPERATION) {
          HandleDecoderError(result);
        }
      }
      break;
    }
    case kWhatSourceSubtitleTracksChanged: {
      if (!source_ || CurrentState() == State::kPreparing) {
        break;
      }
      bool first_subtitle = false;
      {
        std::scoped_lock lock(snapshot_mutex_);
        first_subtitle =
            std::ranges::none_of(query_metadata_.tracks, [](const auto& entry) {
              return entry.info &&
                     entry.info->stream_type() == MediaType::SUBTITLE;
            });
      }
      if (first_subtitle && subtitles_->Selected() < 0 && !active_seek_) {
        subtitles_->SelectDefaultTrack();
      }
      RefreshQueryMetadata();
      if (auto listener = ListenerSnapshot()) {
        listener->OnSubtitleTracksChanged();
      }
      break;
    }
    case kWhatSourceFetchData: {
      int32_t type = 0;
      if (msg->findInt32(kMediaType, &type) &&
          static_cast<MediaType>(type) == MediaType::SUBTITLE) {
        subtitles_->ReadEmbeddedSubtitles();
        break;
      }
      // Trigger scanning; decoders will pull on their own timers
      if (CurrentState() == State::kPlaying ||
          CurrentState() == State::kPaused) {
        PostScanSources();
      }
      break;
    }
    default:
      break;
  }
}

void AvPlayer::OnDecoderNotify(const std::shared_ptr<Message>& msg) {
  int32_t what = 0;
  AVE_CHECK(msg->findInt32(kWhat, &what));
  int64_t generation = 0;
  msg->findInt64("stream_generation", &generation);
  if (what != AVPDecoderBase::kWhatShutdownComplete &&
      generation != stream_generation_) {
    return;
  }
  switch (what) {
    case AVPDecoderBase::kWhatPreviewComplete:
      if (CurrentState() != State::kPlaying && source_) {
        source_->Pause();
      }
      break;
    case AVPDecoderBase::kWhatShutdownComplete: {
      const bool audio = msg->what() == kWhatAudioNotify;
      (audio ? flushing_audio_ : flushing_video_) = SHUT_DOWN;
      FinishCleanup();
      break;
    }
    case AVPDecoderBase::kWhatFlushComplete: {
      if (cleanup_active_) {
        break;
      }
      HandleFlushComplete(msg->what() == kWhatAudioNotify);
      FinishFlushIfPossible();
      break;
    }

    case AVPDecoder::kWhatVideoSizeChanged: {
      std::shared_ptr<MediaMeta> format;
      msg->findObject(kMediaMeta, format);
      if (format) {
        video_width_ = format->width();
        video_height_ = format->height();
        auto listener = ListenerSnapshot();
        if (listener) {
          listener->OnVideoSizeChanged(video_width_, video_height_);
        }
      }
      break;
    }
    case AVPDecoder::kWhatAudioOutputFormatChanged: {
      // TODO: notify listener
      break;
    }
    case AVPDecoder::kWhatFirstTunnelFrame: {
      int64_t pts_us = 0;
      msg->findInt64("pts_us", &pts_us);
      if (generation != 0) {
        AVE_LOG(LS_INFO) << "[VIDEO] [ave_seek] Tunnel first frame rendered: "
                         << "id=" << seek_generation_ << " pts_us=" << pts_us;
      } else {
        AVE_LOG(LS_INFO) << "[VIDEO] Tunnel first frame rendered: pts_us="
                         << pts_us;
      }
      break;
    }
    case AVPDecoder::kWhatEOS: {
      int32_t is_audio = 0;
      msg->findInt32("is_audio", &is_audio);
      if (is_audio) {
        audio_eos_ = true;
        if (sync_controller_ && !tunnel_active_) {
          AVE_LOG(LS_INFO)
              << "Audio EOS reached, switching master clock to system clock";
          sync_controller_->SetClockType(IAVSyncController::ClockType::kSystem);
        }
      } else {
        video_eos_ = true;
      }

      if (!active_seek_ && (!audio_decoder_ || audio_eos_) &&
          (!video_decoder_ || video_eos_)) {
        CompletePlayback();
      }
      break;
    }
    case AVPDecoderBase::kWhatDecoderError:
    case AVPDecoder::kWhatError: {
      status_t err = UNKNOWN_ERROR;
      msg->findInt32(kError, &err);
      HandleDecoderError(err);
      break;
    }
    default:
      break;
  }
}

void AvPlayer::HandleDecoderError(status_t err) {
  command_->setInt32(kError, err);
  Dispatch(lifecycle::Event::kFailure);
}

void AvPlayer::onMessageReceived(const std::shared_ptr<Message>& message) {
  // make message->what() to 4cc
  std::array<char, 5> what_str = {0};
  base::MakeFourCCString(message->what(), what_str.data());
  AVE_LOG(LS_VERBOSE) << "AvPlayer::onMessageReceived:" << what_str.data();
  command_ = message;
  int64_t session = 0;
  if (message->findInt64("session", &session) && session != session_) {
    return;
  }
  if (cleanup_active_ && (message->what() == kWhatSourceNotify ||
                          message->what() == kWhatSourceSeekDone ||
                          message->what() == kWhatScanSources)) {
    return;
  }
  if (AVPSubtitleDecoder::Handles(message->what())) {
    subtitles_->HandleSubtitle(message);
    return;
  }
  switch (message->what()) {
      /************* from avplayer ***************/
    case kWhatSelectTrack: {
      int64_t index = 0;
      int32_t select = 0;
      message->findInt64("track_index", &index);
      message->findInt32("select", &select);
      bool subtitle_selection = false;
      status_t result = INVALID_OPERATION;
      const auto state = CurrentState();
      if (!cleanup_active_ && !active_seek_ && source_ &&
          (state == State::kPrepared || state == State::kPlaying ||
           state == State::kPaused || state == State::kPlaybackCompleted)) {
        const auto track_index = static_cast<size_t>(index);
        const auto embedded = track_index < source_->GetTrackCount()
                                  ? source_->GetTrackInfo(track_index)
                                  : nullptr;
        subtitle_selection =
            track_index >= AVPSubtitleDecoder::kExternalTrackBase ||
            (embedded &&
             AVPSubtitleDecoder::SupportsEmbedded(embedded->codec()));
        if (subtitle_selection) {
          result =
              subtitles_->SelectTrack(static_cast<int32_t>(index), select != 0);
        } else if (track_index >= source_->GetTrackCount() ||
                   (embedded &&
                    (embedded->stream_type() == MediaType::SUBTITLE ||
                     embedded->stream_type() == MediaType::TIMED_TEXT))) {
          result = BAD_VALUE;
        } else {
          const auto& track = embedded;
          if (!track || !source_started_ ||
              (track->stream_type() != MediaType::AUDIO &&
               track->stream_type() != MediaType::VIDEO)) {
            result = source_->SelectTrack(track_index, select != 0);
          }
        }
        if (result == OK && !subtitle_selection) {
          RefreshQueryMetadata();
        }
      }
      std::shared_ptr<media::ReplyToken> reply;
      if (message->senderAwaitsResponse(reply)) {
        auto response = std::make_shared<Message>();
        response->setInt32(kError, result);
        response->postReply(reply);
      }
      break;
    }
    case kWhatSetDataSource:
      if (!Dispatch(lifecycle::Event::kSetSource)) {
        if (auto listener = ListenerSnapshot()) {
          listener->OnDataSourceSet(INVALID_OPERATION);
        }
      }
      break;
    case kWhatCleanupDone:
      ++session_;
      cleanup_active_ = false;
      cleanup_finishing_ = false;
      audio_decoder_.reset();
      video_decoder_.reset();
      audio_render_.reset();
      video_render_.reset();
      source_started_ = false;
      source_notify_.reset();
      flushing_audio_ = flushing_video_ = NONE;
      if (sync_controller_) {
        sync_controller_->Reset();
      }
      if (CurrentState() == State::kResetting) {
        Dispatch(lifecycle::Event::kResetDone);
      } else if (CurrentState() == State::kStopping) {
        Dispatch(lifecycle::Event::kStopped);
      }
      ReplyToWaiters();
      break;
    case kWhatSourceSeekDone: {
      int64_t operation = 0;
      message->findInt64("operation", &operation);
      if (operation != seek_generation_ || !active_seek_) {
        break;
      }
      status_t result = OK;
      message->findInt32(kError, &result);
      CompleteSeek(result);
      break;
    }
    case kWhatFailure:
      Dispatch(lifecycle::Event::kFailure);
      break;
    case kWhatSetVideoRender: {
      std::shared_ptr<VideoRender> render;
      message->findObject(kVideoRender, render);
      if (cleanup_active_) {
        video_render_sink_ = audio_only_ ? nullptr : render;
      } else {
        PerformSetVideoRender(audio_only_ ? nullptr : render);
      }
      if (!cleanup_active_ && !active_seek_) {
        PostScanSources();
      }
      break;
    }

    case kWhatPrepare:
      Dispatch(lifecycle::Event::kPrepare);
      break;
    case kWhatStart:
    case kWhatResume: {
      if (message->contains("auto_start") &&
          !pending_start_with_prepare_async_) {
        break;
      }
      Dispatch(lifecycle::Event::kStart);
      break;
    }
    case kWhatPause:
      Dispatch(lifecycle::Event::kPause);
      break;
    case kWhatSeek:
      Dispatch(lifecycle::Event::kSeek);
      break;
    case kWhatStop:
    case kWhatReset: {
      std::shared_ptr<media::ReplyToken> reply;
      if (message->senderAwaitsResponse(reply)) {
        stop_waiters_.push_back(reply);
      }
      Dispatch(message->what() == kWhatStop ? lifecycle::Event::kStop
                                            : lifecycle::Event::kReset);
      if (!cleanup_active_) {
        ReplyToWaiters();
      }
      break;
    }
    case kWhatScanSources: {
      int32_t generation = 0;
      AVE_CHECK(message->findInt32(kGeneration, &generation));
      if (generation != scan_sources_generation_) {
        AVE_LOG(LS_DEBUG) << "skipping scanSources, generation mismatch "
                          << generation << " vs " << scan_sources_generation_;
        return;
      }

      scan_sources_pending_ = false;

      AVE_LOG(LS_VERBOSE) << "scaning sources, already has audio: "
                          << (audio_decoder_ != nullptr)
                          << ", has video: " << (video_decoder_ != nullptr);

      bool rescan = false;
      if (audio_device_ != nullptr && source_->GetTrackInfo(MediaType::AUDIO) &&
          audio_decoder_ == nullptr) {
        if (InstantiateDecoder(true, audio_decoder_) == WOULD_BLOCK) {
          rescan = true;
        }
      }

      if (!audio_only_ && video_render_sink_ != nullptr &&
          source_->GetTrackInfo(MediaType::VIDEO) &&
          video_decoder_ == nullptr) {
        if (InstantiateDecoder(false, video_decoder_) == WOULD_BLOCK) {
          rescan = true;
        }
      }

      auto source = source_;
      auto done =
          std::make_shared<Message>(kWhatSourceNotify, shared_from_this());
      done->setInt64("session", session_);
      done->setInt32(kWhat, kWhatSourceFeedDone);
      callback_runner_->PostTask([source, done] {
        done->setInt32(kError, source->FeedMoreESData());
        done->post();
      });

      if (rescan) {
        message->post(1000000LL);
        scan_sources_pending_ = true;
      }
      break;
    }

    case kWhatSourceNotify: {
      if (!cleanup_active_) {
        OnSourceNotify(message);
      }
      break;
    }
    case kWhatAudioNotify:
    case kWhatVideoNotify: {
      int32_t event = 0;
      message->findInt32(kWhat, &event);
      if (!cleanup_active_ || event == AVPDecoderBase::kWhatShutdownComplete) {
        OnDecoderNotify(message);
      }
      break;
    }

    default:
      break;
  }
}

}  // namespace player
}  // namespace ave
