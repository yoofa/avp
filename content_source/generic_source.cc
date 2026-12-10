/*
 * generic_source.cc
 * Copyright (C) 2021 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */
#include "generic_source.h"

#include <algorithm>
#include <memory>
#include <string>

#include "base/ave_config.h"
#include "base/checks.h"
#include "base/data_source/file_source.h"
#include "base/errors.h"
#include "base/logging.h"
#include "media/foundation/looper.h"
#include "media/foundation/media_source.h"
#include "media/foundation/media_utils.h"
#include "media/foundation/message.h"

#include "../api/content_source/content_source.h"

namespace ave {
namespace player {

namespace {
const int32_t kDefaultPollBufferingIntervalUs = 1000000;
constexpr int64_t kSubtitleReadAheadUs = 2000000;
}  // namespace

using ave::base::DataSource;
using ave::base::FileSource;
using ave::media::Looper;
using ave::media::MediaSource;
using ave::media::ReplyToken;

GenericSource::GenericSource(
    std::shared_ptr<media::DemuxerFactory> demuxer_factory)
    : fd_(-1),
      offset_(-1),
      length_(-1),
      duration_us_(-1LL),
      bitrate_(-1LL),
      demuxer_factory_(std::move(demuxer_factory)),
      audio_last_dequeue_time_us_(-1),
      video_last_dequeue_time_us_(-1),
      pending_read_buffer_types_(0),
      preparing_(false),
      started_(false),
      is_streaming_(false) {}

GenericSource::~GenericSource() {
  if (looper_) {
    looper_->stop();
    looper_->unregisterHandler(id());
  }
  std::scoped_lock lock(lock_);
  for (auto& source : sources_) {
    source->Stop();
  }
}

void GenericSource::ResetDataSource() {
  uri_.clear();
  offset_ = -1;
  length_ = -1;
  duration_us_ = -1;
  bitrate_ = -1;

  demuxer_.reset();
  sources_.clear();
  subtitle_track_ = {};

  audio_last_dequeue_time_us_ = -1;
  video_last_dequeue_time_us_ = -1;
  pending_read_buffer_types_ = 0;

  preparing_ = false;
  started_ = false;
  is_streaming_ = false;
}

// TODO: implement http source
status_t GenericSource::SetDataSource(const char* url) {
  std::scoped_lock lock(lock_);
  ResetDataSource();

  uri_ = url;
  return 0;
}

status_t GenericSource::SetDataSource(int fd, int64_t offset, int64_t length) {
  std::scoped_lock lock(lock_);
  AVE_LOG(LS_VERBOSE) << "SetDataSource fd: " << fd << ", offset: " << offset
                      << ", length: " << length;
  ResetDataSource();

  fd_.reset(dup(fd));
  offset_ = offset;
  length_ = length;

  return 0;
}

status_t GenericSource::SetDataSource(std::shared_ptr<DataSource> data_source) {
  std::scoped_lock lock(lock_);
  ResetDataSource();
  data_source_ = std::move(data_source);
  return 0;
}

void GenericSource::Prepare() {
  std::scoped_lock lock(lock_);
  if (looper_ == nullptr) {
    looper_ = std::make_shared<Looper>();
    looper_->setName("GenericSource");
    looper_->registerHandler(shared_from_this());
    looper_->start();
  }

  auto message = std::make_shared<Message>(kWhatPrepare, shared_from_this());
  message->post();
}

void GenericSource::Start() {
  std::scoped_lock lock(lock_);

  if (audio_track_.source != nullptr) {
    PostReadBuffer(MediaType::AUDIO);
  }

  if (video_track_.source != nullptr) {
    PostReadBuffer(MediaType::VIDEO);
  }

  started_ = true;
}

void GenericSource::Stop() {
  std::scoped_lock lock(lock_);
  started_ = false;
  ++read_generation_;
  if (looper_) {
    std::make_shared<Message>(kWhatStop, shared_from_this())->post();
  }
}

void GenericSource::Pause() {
  std::scoped_lock lock(lock_);
  started_ = false;
}

void GenericSource::Resume() {
  std::scoped_lock lock(lock_);
  started_ = true;
}

status_t GenericSource::SeekTo(int64_t seek_time_us, SeekMode mode) {
  auto message = std::make_shared<Message>(kWhatSeek, shared_from_this());
  message->setInt64("seek_time_us", seek_time_us);
  message->setInt32("mode", mode);

  std::shared_ptr<Message> response;
  status_t err = message->postAndWaitResponse(response);
  if (err == ave::OK && response != nullptr) {
    AVE_CHECK(response->findInt32("err", &err));
  }
  return err;
}

std::shared_ptr<MediaMeta> GenericSource::GetFormat() {
  std::scoped_lock lock(lock_);
  return source_format_;
}

std::shared_ptr<MediaMeta> GenericSource::GetTrackInfo(
    size_t track_index) const {
  std::scoped_lock lock(lock_);
  AVE_DCHECK(track_index < sources_.size());
  if (track_index >= sources_.size()) {
    return nullptr;
  }

  return sources_[track_index]->GetFormat();
}

std::shared_ptr<MediaMeta> GenericSource::GetTrackInfo(
    MediaType track_type) const {
  std::scoped_lock lock(lock_);

  switch (track_type) {
    case MediaType::VIDEO:
      return video_track_.source ? video_track_.source->GetFormat() : nullptr;
    case MediaType::SUBTITLE:
      return subtitle_track_.source ? subtitle_track_.source->GetFormat()
                                    : nullptr;
    case MediaType::AUDIO:
      return audio_track_.source ? audio_track_.source->GetFormat() : nullptr;
    default:
      return nullptr;
  }
}

status_t GenericSource::DequeueAccessUnit(
    MediaType track_type,
    std::shared_ptr<MediaFrame>& access_unit) {
  std::scoped_lock lock(lock_);
  AVE_LOG(LS_VERBOSE) << "DequeueAccessUnit, type: " << track_type;

  if (track_type == MediaType::SUBTITLE) {
    status_t status = OK;
    if (!subtitle_track_.packet_source ||
        !subtitle_track_.packet_source->HasBufferAvailable(&status)) {
      return status == OK ? WOULD_BLOCK : status;
    }
    return subtitle_track_.packet_source->DequeueAccessUnit(access_unit);
  }
  if (!started_) {
    return ave::WOULD_BLOCK;
  }

  if (track_type != MediaType::VIDEO && track_type != MediaType::AUDIO) {
    return INVALID_OPERATION;
  }
  auto& track = track_type == MediaType::VIDEO ? video_track_ : audio_track_;

  if (track.source == nullptr) {
    return ave::WOULD_BLOCK;
  }

  status_t result = ave::OK;

  if (!track.packet_source->HasBufferAvailable(&result)) {
    AVE_LOG(LS_VERBOSE) << "DequeueAccessUnit: no buffer available, type="
                        << static_cast<int>(track_type)
                        << " source=" << track.packet_source.get();
    if (result == ave::OK) {
      PostReadBuffer(track_type);
      return ave::WOULD_BLOCK;
    }
    return result;
  }

  AVE_LOG(LS_VERBOSE) << "DequeueAccessUnit: HAS buffer available, type="
                      << static_cast<int>(track_type)
                      << " source=" << track.packet_source.get();

  result = track.packet_source->DequeueAccessUnit(access_unit);

  // TODO(youfa) judge to read more data here.

  if (result != ave::OK) {
    return result;
  }

  int64_t time_us = 0;
  if (access_unit->meta()->stream_type() == MediaType::VIDEO) {
    auto pts = access_unit->video_info()->pts;
    if (pts.IsFinite()) {
      time_us = pts.us();
    }
    video_last_dequeue_time_us_ = time_us;
  } else {
    auto pts = access_unit->audio_info()->pts;
    if (pts.IsFinite()) {
      time_us = pts.us();
    }
    audio_last_dequeue_time_us_ = time_us;
  }

  return result;
}

status_t GenericSource::GetDuration(int64_t* duration_us) {
  std::scoped_lock lock(lock_);
  *duration_us = duration_us_;
  return ave::OK;
}

size_t GenericSource::GetTrackCount() const {
  std::scoped_lock lock(lock_);
  return sources_.size();
}

status_t GenericSource::SelectTrack(size_t track_index, bool select) {
  return SelectTrackAt(track_index, select, -1);
}

status_t GenericSource::SelectTrackAt(size_t track_index,
                                      bool select,
                                      int64_t position_us) {
  {
    std::scoped_lock lock(lock_);
    if (!looper_ || track_index >= sources_.size() ||
        looper_->isCurrentThread()) {
      return ave::INVALID_OPERATION;
    }
  }

  // Serialize selection with read-ahead, which releases lock_ during I/O.
  auto message =
      std::make_shared<Message>(kWhatSelectTrack, shared_from_this());
  message->setInt64("track_index", static_cast<int64_t>(track_index));
  message->setInt32("select", select);
  message->setInt64("position_us", position_us);
  std::shared_ptr<Message> response;
  status_t err = message->postAndWaitResponse(response);
  if (err == ave::OK) {
    AVE_CHECK(response && response->findInt32("err", &err));
  }
  return err;
}

status_t GenericSource::OnSelectTrack(size_t track_index,
                                      bool select,
                                      int64_t position_us) {
  if (track_index >= sources_.size()) {
    return ave::INVALID_OPERATION;
  }

  if (!select) {
    if (subtitle_track_.source && subtitle_track_.index == track_index) {
      subtitle_track_.source->Stop();
      subtitle_track_ = {};
      return OK;
    }
    return INVALID_OPERATION;
  }

  const auto source = sources_[track_index];
  auto meta = source->GetFormat();
  auto stream_type = meta->stream_type();

  switch (stream_type) {
    case MediaType::SUBTITLE: {
      if (meta->codec() != media::CodecId::AVE_CODEC_ID_SUBRIP &&
          meta->codec() != media::CodecId::AVE_CODEC_ID_MOV_TEXT &&
          meta->codec() != media::CodecId::AVE_CODEC_ID_TTML &&
          meta->codec() != media::CodecId::AVE_CODEC_ID_ASS &&
          meta->codec() != media::CodecId::AVE_CODEC_ID_SSA &&
          meta->codec() != media::CodecId::AVE_CODEC_ID_DVD_SUBTITLE &&
          meta->codec() != media::CodecId::AVE_CODEC_ID_XSUB &&
          meta->codec() != media::CodecId::AVE_CODEC_ID_DVB_SUBTITLE &&
          meta->codec() != media::CodecId::AVE_CODEC_ID_DVB_TELETEXT &&
          meta->codec() != media::CodecId::AVE_CODEC_ID_EIA_608 &&
          meta->codec() != media::CodecId::AVE_CODEC_ID_EIA_708 &&
          meta->codec() != media::CodecId::AVE_CODEC_ID_WEBVTT &&
          meta->codec() != media::CodecId::AVE_CODEC_ID_HDMV_PGS_SUBTITLE) {
        return INVALID_OPERATION;
      }
      if (subtitle_track_.source != source) {
        const auto status = source->Start(nullptr);
        if (status != OK) {
          return status;
        }
        if (subtitle_track_.source) {
          subtitle_track_.source->Stop();
        }
        subtitle_track_ = {
            .index = track_index,
            .media_type = stream_type,
            .source = source,
            .packet_source = std::make_shared<PacketSource>(meta)};
      }
      const auto playhead = std::max<int64_t>(0, position_us);
      ReadQueuedSubtitles(playhead, playhead);
      return OK;
    }
    case MediaType::AUDIO:
    case MediaType::VIDEO: {
      Track* track =
          stream_type == MediaType::AUDIO ? &audio_track_ : &video_track_;

      if (track->source != nullptr && track->index == track_index) {
        return ave::OK;
      }

      // The player selects audio/video tracks before creating the decoders.
      status_t status = source->Start(nullptr);
      if (status != ave::OK) {
        return status;
      }
      if (track->source) {
        track->source->Stop();
      }
      track->index = track_index;
      track->source = source;
      track->packet_source = std::make_shared<PacketSource>(meta);
      if (stream_type == MediaType::VIDEO) {
        NotifyVideoSizeChanged(meta);
      }
      return ave::OK;
    }

    default: {
      return ave::INVALID_OPERATION;
    }
  }
}

/***************************************/
status_t GenericSource::InitFromDataSource() {
  AVE_LOG(LS_VERBOSE) << "GenericSource::InitFromDataSource";

  std::shared_ptr<DataSource> datasource;
  datasource = data_source_;

  AVE_CHECK(datasource != nullptr);

  lock_.unlock();
  demuxer_ = demuxer_factory_ ? demuxer_factory_->CreateDemuxer(datasource, {})
                              : nullptr;

  if (demuxer_ == nullptr) {
    AVE_LOG(LS_ERROR) << "Failed to create demuxer";
    lock_.lock();
    return ave::UNKNOWN_ERROR;
  }

  std::shared_ptr<MediaMeta> source_format;

  demuxer_->GetFormat(source_format);

  size_t num_tracks = demuxer_->GetTrackCount();
  AVE_LOG(LS_VERBOSE) << "GenericSource::InitFromDataSource track_count="
                      << num_tracks;
  if (num_tracks == 0) {
    AVE_LOG(LS_ERROR) << "InitFromDataSource, source has no track!";
    lock_.lock();
    return ave::UNKNOWN_ERROR;
  }
  lock_.lock();

  source_format_ = source_format;
  next_demuxer_track_ = num_tracks;

  if (source_format_ != nullptr) {
    duration_us_ = source_format_->duration().us_or(-1);
  }

  int64_t total_bitrate = 0;

  for (size_t i = 0; i < num_tracks; i++) {
    auto source = demuxer_->GetTrack(i);
    if (source == nullptr) {
      continue;
    }

    std::shared_ptr<MediaMeta> format;
    demuxer_->GetTrackFormat(format, i);

    if (format == nullptr) {
      AVE_LOG(LS_WARNING) << "no metadata for track " << i << ", skipping";
      continue;
    }

    sources_.push_back(source);

    Track* track = nullptr;
    const auto stream_type = format->stream_type();
    const char* stream_tag = media::get_media_type_log_tag(stream_type);
    if (stream_type == MediaType::AUDIO) {
      AVE_LOG(LS_INFO) << stream_tag << " GenericSource track[" << i
                       << "] mime=" << format->mime()
                       << " sample_rate=" << format->sample_rate();
      track = &audio_track_;
    } else if (stream_type == MediaType::VIDEO) {
      AVE_LOG(LS_INFO) << stream_tag << " GenericSource track[" << i
                       << "] mime=" << format->mime()
                       << " width=" << format->width()
                       << " height=" << format->height();
      track = &video_track_;
    } else {
      AVE_LOG(LS_INFO) << stream_tag << " GenericSource track[" << i
                       << "] mime=" << format->mime();
    }

    if (track != nullptr) {
      track->index = sources_.size() - 1;
      track->source = source;
      track->packet_source = std::make_shared<PacketSource>(format);
    }

    AVE_LOG(LS_VERBOSE) << "InitFromDataSource track[" << i << "]: ";

    auto duration_us = format->duration().us_or(-1);
    if (duration_us > duration_us_) {
      duration_us_ = duration_us;
    }

    auto bitrate = format->bitrate();
    if (bitrate >= 0) {
      total_bitrate += bitrate;
    }
  }

  bitrate_ = total_bitrate;

  AVE_LOG(LS_VERBOSE) << "initFromDataSource done. tracks.size: "
                      << sources_.size();

  if (sources_.empty()) {
    return ave::UNKNOWN_ERROR;
  }

  return ave::OK;
}

void GenericSource::OnPrepare() {
  AVE_LOG(LS_VERBOSE) << "OnPrepare, data_source_:" << data_source_;
  // create DataSource
  if (data_source_ == nullptr) {
    if (!uri_.empty()) {
      const char* uri = uri_.c_str();
      // AVE_LOG(LS_INFO) << "onPrepare, uri (" << uri << ")";
      if (!strncasecmp("http://", uri, 7) || !strncasecmp("https://", uri, 8)) {
        // TODO: create http source
      } else if (!strncasecmp("file://", uri, 7)) {
        uri += 7;
        auto file_source = std::make_shared<FileSource>(uri);
        if (file_source->InitCheck() == ave::OK) {
          data_source_ = std::move(file_source);
        }
      } else if (!strncasecmp("fd://", uri, 5)) {
        uri += 5;
        char* end = nullptr;
        int fd = static_cast<int>(strtol(uri, &end, 10));
        if (end != uri) {
          int64_t offset = 0;
          int64_t length = -1;

          if (*end == ':') {
            uri = end + 1;
            offset = strtoll(uri, &end, 10);
            if (end != uri && *end == ':') {
              uri = end + 1;
              length = strtoll(uri, &end, 10);
            }
          }

          if (end != uri) {
            auto file_source =
                std::make_shared<FileSource>(dup(fd), offset, length);
            if (file_source->InitCheck() == ave::OK) {
              data_source_ = std::move(file_source);
            }
          }
        }
      } else {
        // treat as file path
        auto file_source = std::make_shared<FileSource>(uri);
        if (file_source->InitCheck() == ave::OK) {
          data_source_ = std::move(file_source);
        }
      }
    } else {
      auto file_source =
          std::make_shared<FileSource>(dup(fd_.get()), offset_, length_);
      if (file_source->InitCheck() == ave::OK) {
        data_source_ = std::move(file_source);
      }
    }

    if (data_source_ == nullptr) {
      AVE_LOG(LS_ERROR) << "Failed to create DataSource";
      NotifyPreparedAndCleanup(ave::UNKNOWN_ERROR);
      return;
    }
  }
  // TODO: if streaming, wrap data source with cache source

  // probe source and init demuxer
  status_t err = InitFromDataSource();
  if (err != ave::OK) {
    NotifyPreparedAndCleanup(err);
    return;
  }

  if (video_track_.source != nullptr) {
    auto format = video_track_.source->GetFormat();
    NotifyVideoSizeChanged(format);
  }

  // FIXME: how to confirm can seek ?
  NotifyFlagsChanged(FLAG_CAN_PAUSE | FLAG_CAN_SEEK | FLAG_CAN_SEEK_BACKWARD |
                     FLAG_CAN_SEEK_FORWARD);

  FinishPrepare();

  AVE_LOG(LS_VERBOSE) << "OnPrepare Done";
}

void GenericSource::FinishPrepare() {
  AVE_LOG(LS_VERBOSE) << "FinishPrepare";
  status_t err = StartSources();
  if (err != ave::OK) {
    NotifyPreparedAndCleanup(err);
    return;
  }

  if (is_streaming_) {
    // TODO: (yofua) when streaming, notify until buffering done
  } else {
    NotifyPrepared();
  }

  if (video_track_.source != nullptr) {
    PostReadBuffer(MediaType::VIDEO);
  }

  if (audio_track_.source != nullptr) {
    PostReadBuffer(MediaType::AUDIO);
  }
}

status_t GenericSource::StartSources() {
  if (video_track_.source != nullptr) {
    status_t err = video_track_.source->Start(nullptr);
    if (err != ave::OK) {
      AVE_LOG(LS_ERROR) << "Failed to start video source";
      return err;
    }
  }

  if (audio_track_.source != nullptr) {
    status_t err = audio_track_.source->Start(nullptr);
    if (err != ave::OK) {
      AVE_LOG(LS_ERROR) << "Failed to start audio source";
      return err;
    }
  }

  return ave::OK;
}

void GenericSource::NotifyPreparedAndCleanup(status_t err) {
  if (err != ave::OK) {
    // TODO(youfa) reset data source
    ResetDataSource();
  }
  NotifyPrepared(err);
}

void GenericSource::SchedulePollBuffering() {
  auto msg = std::make_shared<Message>(kWhatPollBuffering, shared_from_this());
  msg->post(kDefaultPollBufferingIntervalUs);
}

void GenericSource::OnPollBuffering() {
  // TODO: finish buffering and notify prepared

  SchedulePollBuffering();
}

void GenericSource::PostReadBuffer(MediaType track_type) {
  if ((pending_read_buffer_types_ & (1 << static_cast<uint32_t>(track_type))) ==
      0) {
    pending_read_buffer_types_ |= (1 << static_cast<uint32_t>(track_type));
    auto message =
        std::make_shared<Message>(kWhatReadBuffer, shared_from_this());
    message->setInt32("track_type", static_cast<int32_t>(track_type));
    message->setInt64("generation", read_generation_);
    message->post();
  }
}

void GenericSource::OnReadBuffer(const std::shared_ptr<Message>& message) {
  int64_t generation = 0;
  if (!message->findInt64("generation", &generation) ||
      generation != read_generation_) {
    return;
  }
  int32_t type = 0;
  AVE_CHECK(message->findInt32("track_type", &type));
  // AVE_DCHECK(type >= 0 && type < static_cast<int32_t>(MediaType::MAX));
  auto track_type = static_cast<MediaType>(type);
  pending_read_buffer_types_ &= ~(1 << type);
  ReadBuffer(track_type);
}

status_t GenericSource::ReadBuffer(MediaType track_type,
                                   int64_t seek_time_us,
                                   SeekMode seek_mode,
                                   int64_t* first_pts_us) {
  size_t max_buffers = 1;
  Track* track = nullptr;
  switch (track_type) {
    case MediaType::VIDEO:
      max_buffers = 8;
      track = &video_track_;
      break;
    case MediaType::AUDIO:
      max_buffers = 64;
      track = &audio_track_;
      break;
    default:
      break;
  }

  if (track == nullptr || track->source == nullptr) {
    return INVALID_OPERATION;
  }

  MediaSource::ReadOptions read_options;

  if (seek_time_us >= 0) {
    read_options.SetSeekTo(
        seek_time_us,
        static_cast<MediaSource::ReadOptions::SeekMode>(seek_mode));
  }

  const bool could_read_multiple = track->source->SupportReadMultiple();
  if (could_read_multiple) {
    read_options.SetNonBlocking();
  }

  for (size_t num_buffer = 0; num_buffer < max_buffers;) {
    std::vector<std::shared_ptr<MediaFrame>> media_packets;
    status_t err = ave::OK;

    // will unlock later, add reference
    auto source = track->source;

    lock_.unlock();
    if (could_read_multiple) {
      err = source->ReadMultiple(media_packets, max_buffers - num_buffer,
                                 &read_options);
    } else {
      std::shared_ptr<MediaFrame> packet;
      err = source->Read(packet, &read_options);
      if (err == ave::OK && packet != nullptr) {
        media_packets.push_back(packet);
      }
    }
    lock_.lock();
    AddDiscoveredSubtitleTracks();
    if (demuxer_->SeekAffectsAllTracks()) {
      ReadQueuedSubtitles();
    } else if (!media_packets.empty() &&
               media_packets.back()->meta()->pts().IsFinite() &&
               seek_time_us < 0) {
      ReadQueuedSubtitles(media_packets.back()->meta()->pts().us());
    }
    read_options.ClearSeekTo();
    if (track->packet_source == nullptr) {
      return INVALID_OPERATION;
    }

    for (const auto& packet : media_packets) {
      if (num_buffer == 0 && first_pts_us && packet->meta()->pts().IsFinite()) {
        *first_pts_us = packet->meta()->pts().us();
        AVE_LOG_IF(LS_INFO, base::AveConfig::GetInstance().seek_logs_enabled())
            << media::get_media_type_log_tag(track_type)
            << " [ave_seek] GenericSource first packet:"
            << " track_seek_us=" << seek_time_us
            << " first_pts_us=" << *first_pts_us;
      }
      track->packet_source->QueueAccessunit(packet);
      ++num_buffer;
    }

    if (err != OK && err != WOULD_BLOCK) {
      track->packet_source->SignalEOS(err);
    }
    if (err != OK || media_packets.empty()) {
      return num_buffer > 0 ? OK : (err == OK ? WOULD_BLOCK : err);
    }
  }
  return OK;
}

void GenericSource::AddDiscoveredSubtitleTracks() {
  const size_t count = demuxer_->GetTrackCount();
  const auto previous = sources_.size();
  for (; next_demuxer_track_ < count; ++next_demuxer_track_) {
    std::shared_ptr<MediaMeta> format;
    if (demuxer_->GetTrackFormat(format, next_demuxer_track_) != OK ||
        !format || format->stream_type() != MediaType::SUBTITLE) {
      continue;
    }
    if (auto track = demuxer_->GetTrack(next_demuxer_track_)) {
      sources_.push_back(std::move(track));
    }
  }
  if (sources_.size() != previous) {
    if (auto target = notify()) {
      target->OnSubtitleTracksChanged();
    }
  }
}

void GenericSource::ReadQueuedSubtitles(int64_t horizon_us, int64_t seek_us) {
  if (!subtitle_track_.source) {
    return;
  }
  const bool shared_cursor = demuxer_->SeekAffectsAllTracks();
  MediaSource::ReadOptions options;
  if (shared_cursor) {
    options.SetNonBlocking();
  } else {
    horizon_us =
        std::clamp<int64_t>(horizon_us, 0, INT64_MAX - kSubtitleReadAheadUs) +
        kSubtitleReadAheadUs;
    if (seek_us >= 0) {
      subtitle_read_through_us_ = -1;
      options.SetSeekTo(seek_us, MediaSource::ReadOptions::SEEK_PREVIOUS_SYNC);
    }
  }
  bool queued = false;
  for (int count = 0;
       shared_cursor || (count < 64 && subtitle_read_through_us_ < horizon_us);
       ++count) {
    std::shared_ptr<MediaFrame> frame;
    const auto source = subtitle_track_.source;
    lock_.unlock();
    const auto status = source->Read(frame, &options);
    lock_.lock();
    options.ClearSeekTo();
    if (status != OK || !frame) {
      if (!shared_cursor && status != WOULD_BLOCK) {
        subtitle_read_through_us_ = INT64_MAX;
      }
      break;
    }
    if (!shared_cursor) {
      subtitle_read_through_us_ =
          frame->meta()->pts().us_or(subtitle_read_through_us_);
    }
    subtitle_track_.packet_source->QueueAccessunit(frame);
    queued = true;
  }
  if (queued) {
    if (auto target = notify()) {
      target->OnFetchData(MediaType::SUBTITLE);
    }
  }
}
status_t GenericSource::DoSeek(int64_t seek_time_us, SeekMode mode) {
  AVE_LOG_IF(LS_INFO, base::AveConfig::GetInstance().seek_logs_enabled())
      << "[ave_seek] GenericSource seek: target_us=" << seek_time_us
      << " mode=" << SeekModeToString(mode);
  if (audio_track_.packet_source) {
    audio_track_.packet_source->Clear();
  }
  if (video_track_.packet_source) {
    video_track_.packet_source->Clear();
  }

  if (subtitle_track_.packet_source) {
    subtitle_track_.packet_source->Clear();
  }

  int64_t video_time_us = seek_time_us;
  if (video_track_.source) {
    const status_t result =
        ReadBuffer(MediaType::VIDEO, seek_time_us, mode, &video_time_us);
    if (result != OK) {
      return result;
    }
    video_last_dequeue_time_us_ = video_time_us;
  }

  if (audio_track_.source) {
    const bool has_video = video_track_.source != nullptr;
    const bool shared_seek = has_video && demuxer_->SeekAffectsAllTracks();
    int64_t audio_time_us = video_time_us;
    const status_t result =
        ReadBuffer(MediaType::AUDIO,
                   shared_seek ? -1 : std::max<int64_t>(0, video_time_us),
                   has_video ? SEEK_PREVIOUS_SYNC : mode, &audio_time_us);
    if (result != OK && (!has_video || result != media::ERROR_END_OF_STREAM)) {
      return result;
    }
    audio_last_dequeue_time_us_ = audio_time_us;
  }

  if (!demuxer_->SeekAffectsAllTracks()) {
    const auto landing_us = std::max<int64_t>(0, video_time_us);
    ReadQueuedSubtitles(landing_us, landing_us);
  }
  return ave::OK;
}

void GenericSource::onMessageReceived(const std::shared_ptr<Message>& message) {
  std::scoped_lock lock(lock_);
  switch (message->what()) {
    case kWhatPrepare: {
      OnPrepare();
      break;
    }

    case kWhatStop: {
      preparing_ = false;
      pending_read_buffer_types_ = 0;
      for (auto& source : sources_) {
        source->Stop();
      }
      sources_.clear();
      subtitle_track_ = {};
      audio_track_ = {};
      video_track_ = {};
      demuxer_.reset();
      break;
    }

    case kWhatReadBuffer: {
      OnReadBuffer(message);
      break;
    }

    case kWhatSelectTrack:
    case kWhatSeek: {
      status_t err{OK};
      auto response = std::make_shared<Message>();
      if (message->what() == kWhatSelectTrack) {
        int64_t track_index = 0;
        int32_t select = 0;
        AVE_CHECK(message->findInt64("track_index", &track_index));
        AVE_CHECK(message->findInt32("select", &select));
        int64_t position_us = -1;
        message->findInt64("position_us", &position_us);
        err = OnSelectTrack(static_cast<size_t>(track_index), select != 0,
                            position_us);
      } else {
        int64_t seek_time_us = -1;
        int32_t mode = -1;
        AVE_CHECK(message->findInt64("seek_time_us", &seek_time_us));
        AVE_CHECK(message->findInt32("mode", &mode));
        err = DoSeek(seek_time_us, static_cast<SeekMode>(mode));
      }
      response->setInt32("err", err);

      std::shared_ptr<ReplyToken> replyID;
      AVE_CHECK(message->senderAwaitsResponse(replyID));
      response->postReply(replyID);

      break;
    }
  }
}

void GenericSource::NotifyPrepared(status_t err) {
  if (auto callback = notify()) {
    callback->OnPrepared(err);
  }
}

void GenericSource::NotifyFlagsChanged(int32_t flags) {
  if (auto callback = notify()) {
    callback->OnFlagsChanged(flags);
  }
}

void GenericSource::NotifyVideoSizeChanged(std::shared_ptr<MediaMeta>& format) {
  if (auto callback = notify()) {
    callback->OnVideoSizeChanged(format);
  }
}

void GenericSource::NotifyBuffering(int32_t percentage) {
  if (auto callback = notify()) {
    callback->OnBufferingUpdate(percentage);
  }
}

}  // namespace player
}  // namespace ave
