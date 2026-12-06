/*
 * mp4_demuxer.cc
 * Copyright (C) 2026 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "mp4_demuxer.h"

#include <algorithm>
#include <array>
#include <utility>

#include "base/ave_config.h"
#include "base/logging.h"
#include "base/units/time_delta.h"
#include "isobmff/box_reader.h"
#include "isobmff/box_types.h"
#include "media/foundation/media_errors.h"
#include "media/foundation/media_mimes.h"

namespace ave {
namespace player {

using isobmff::BoxHeader;
using isobmff::SampleInfo;
using isobmff::SampleTable;

using isobmff::FourCCToString;
using isobmff::ReadBoxHeader;

using isobmff::FOURCC_free;
using isobmff::FOURCC_ftyp;
using isobmff::FOURCC_mdat;
using isobmff::FOURCC_moof;
using isobmff::FOURCC_moov;
using isobmff::FOURCC_skip;
using isobmff::FOURCC_wide;

using media::ERROR_END_OF_STREAM;
using media::ERROR_IO;
using media::ERROR_MALFORMED;

static constexpr off64_t kMaxBoxSize = 256LL * 1024 * 1024;  // 256 MB

// ========== Mp4Source ==========

Mp4Source::Mp4Source(Mp4Demuxer* demuxer,
                     size_t track_index,
                     std::shared_ptr<MediaMeta> format)
    : demuxer_(demuxer),
      track_index_(track_index),
      format_(std::move(format)) {}

status_t Mp4Source::Start(std::shared_ptr<ave::media::Message> /*params*/) {
  started_ = true;
  return OK;
}

status_t Mp4Source::Stop() {
  started_ = false;
  return OK;
}

std::shared_ptr<MediaMeta> Mp4Source::GetFormat() {
  return format_;
}

status_t Mp4Source::Read(std::shared_ptr<MediaFrame>& frame,
                         const ReadOptions* options) {
  if (!started_) {
    return NO_INIT;
  }
  return demuxer_->ReadSample(track_index_, frame, options);
}

// ========== Mp4Demuxer ==========

Mp4Demuxer::Mp4Demuxer(std::shared_ptr<DataSource> data_source)
    : Demuxer(std::move(data_source)),
      en_debug_log_(base::AveConfig::GetInstance().demuxer_logs_enabled()) {
  AVE_LOG(LS_VERBOSE) << "Mp4Demuxer created";
}

Mp4Demuxer::~Mp4Demuxer() {
  AVE_LOG(LS_VERBOSE) << "Mp4Demuxer destroyed";
}

std::optional<DemuxerSniffResult> Mp4Demuxer::Sniff(
    const std::shared_ptr<DataSource>& data_source) {
  std::array<uint8_t, 12> header = {};
  if (!data_source || data_source->ReadAt(0, header.data(), header.size()) !=
                          static_cast<ssize_t>(header.size())) {
    return std::nullopt;
  }

  const uint32_t box_size = (static_cast<uint32_t>(header[0]) << 24) |
                            (static_cast<uint32_t>(header[1]) << 16) |
                            (static_cast<uint32_t>(header[2]) << 8) | header[3];
  if (box_size < 8 || header[4] != 'f' || header[5] != 't' ||
      header[6] != 'y' || header[7] != 'p') {
    return std::nullopt;
  }
  return DemuxerSniffResult{media::MEDIA_MIMETYPE_CONTAINER_MPEG4};
}

std::vector<std::string> Mp4Demuxer::SupportedContainerMimeTypes() {
  return {media::MEDIA_MIMETYPE_CONTAINER_MPEG4, "audio/mp4", "application/mp4",
          "video/quicktime"};
}

const char* Mp4Demuxer::name() {
  return "Mp4Demuxer";
}

status_t Mp4Demuxer::Init() {
  off64_t file_size = 0;
  if (data_source_->GetSize(&file_size) != OK || file_size <= 0) {
    AVE_LOG(LS_ERROR) << "Mp4Demuxer: cannot get file size";
    return ERROR_IO;
  }

  AVE_LOG(LS_VERBOSE) << "Mp4Demuxer::Init file_size=" << file_size;

  status_t err = ParseBoxes(file_size);
  if (err != OK) {
    AVE_LOG(LS_ERROR) << "Mp4Demuxer: failed to parse boxes: " << err;
    return err;
  }

  if (tracks_.empty()) {
    AVE_LOG(LS_ERROR) << "Mp4Demuxer: no tracks found";
    return ERROR_MALFORMED;
  }

  // Build source format
  source_format_ = MediaMeta::CreatePtr(media::MediaType::UNKNOWN,
                                        MediaMeta::FormatType::kTrack);

  // Find overall duration (max of all tracks)
  int64_t max_duration_us = 0;
  for (const auto& track : tracks_) {
    max_duration_us = std::max(max_duration_us, track.movie.duration_us);
  }
  if (max_duration_us > 0) {
    source_format_->SetDuration(base::TimeDelta::Micros(max_duration_us));
  }

  initialized_ = true;
  AVE_LOG(LS_INFO) << "Mp4Demuxer::Init done, " << tracks_.size()
                   << " tracks, duration=" << max_duration_us / 1000 << "ms";
  return OK;
}

status_t Mp4Demuxer::GetFormat(std::shared_ptr<MediaMeta>& format) {
  if (!initialized_) {
    return NO_INIT;
  }
  format = source_format_;
  return OK;
}

size_t Mp4Demuxer::GetTrackCount() {
  return tracks_.size();
}

status_t Mp4Demuxer::GetTrackFormat(std::shared_ptr<MediaMeta>& format,
                                    size_t track_index) {
  if (track_index >= tracks_.size()) {
    return BAD_VALUE;
  }
  format = tracks_[track_index].movie.meta;
  return OK;
}

std::shared_ptr<MediaSource> Mp4Demuxer::GetTrack(size_t track_index) {
  if (track_index >= tracks_.size()) {
    return nullptr;
  }
  return std::make_shared<Mp4Source>(this, track_index,
                                     tracks_[track_index].movie.meta);
}

// ========== Box Parsing ==========

status_t Mp4Demuxer::ParseBoxes(off64_t end_offset) {
  isobmff::Movie movie;
  std::vector<BoxHeader> media_data;
  off64_t offset = 0;
  while (offset < end_offset) {
    BoxHeader header{};
    status_t err = ReadBoxHeader(data_source_.get(), offset, &header);
    if (err != OK) {
      if (offset > 0) {
        // May have reached end of file, not an error if we parsed something
        break;
      }
      return err;
    }

    if (header.size > end_offset - offset)
      return ERROR_MALFORMED;
    if (header.size > kMaxBoxSize && header.type != FOURCC_mdat) {
      if (header.type == FOURCC_moof)
        return ERROR_MALFORMED;
      AVE_LOG(LS_WARNING) << "Skipping oversized box, size=" << header.size;
      offset += header.size;
      continue;
    }

    std::array<char, 5> fourcc = {0};
    FourCCToString(header.type, fourcc.data());
    AVE_LOG(LS_VERBOSE) << "Box '" << fourcc.data()
                        << "' offset=" << header.offset
                        << " size=" << header.size;

    switch (header.type) {
      case FOURCC_moov:
        err = isobmff::ParseMovie(data_source_.get(), header, true, movie);
        if (err != OK) {
          return err;
        }
        break;

      case FOURCC_moof:
        if (movie.tracks.empty())
          return ERROR_MALFORMED;
        err = isobmff::IndexMovieFragment(data_source_.get(), header,
                                          end_offset, movie.fragment_defaults);
        if (err != OK)
          return err;
        break;

      case FOURCC_mdat:
        media_data.push_back(header);
        break;

      case FOURCC_free:
      case FOURCC_skip:
      case FOURCC_wide:
      case FOURCC_ftyp:
      default:
        break;
    }

    off64_t next = header.offset + header.size;
    if (next <= offset) {
      break;  // prevent infinite loop
    }
    offset = next;
  }

  const status_t err =
      isobmff::ValidateFragmentSamples(movie.fragment_defaults, media_data);
  if (err != OK)
    return err;
  for (auto& description : movie.tracks) {
    Track track{.movie = std::move(description)};
    auto fragment = movie.fragment_defaults.find(track.movie.id);
    if (fragment != movie.fragment_defaults.end()) {
      track.fragment_samples = std::move(fragment->second.samples);
    }
    for (const auto& sample : track.fragment_samples) {
      track.movie.duration_us =
          std::max(track.movie.duration_us, sample.pts_us + sample.duration_us);
    }
    if (!track.fragment_samples.empty()) {
      track.movie.meta->SetDuration(
          base::TimeDelta::Micros(track.movie.duration_us));
    }
    tracks_.push_back(std::move(track));
  }
  return OK;
}

// ========== Sample Reading ==========

status_t Mp4Demuxer::ReadSample(size_t track_index,
                                std::shared_ptr<MediaFrame>& frame,
                                const MediaSource::ReadOptions* options) {
  std::scoped_lock lock(mutex_);

  if (track_index >= tracks_.size()) {
    return BAD_VALUE;
  }

  auto& track = tracks_[track_index];

  // Handle seek
  if (options) {
    int64_t seek_time_us = 0;
    MediaSource::ReadOptions::SeekMode mode =
        MediaSource::ReadOptions::SEEK_PREVIOUS_SYNC;
    if (options->GetSeekTo(&seek_time_us, &mode)) {
      int flags = SampleTable::kFlagBefore;
      switch (mode) {
        case MediaSource::ReadOptions::SEEK_PREVIOUS_SYNC:
          flags = SampleTable::kFlagBefore;
          break;
        case MediaSource::ReadOptions::SEEK_NEXT_SYNC:
          flags = SampleTable::kFlagAfter;
          break;
        case MediaSource::ReadOptions::SEEK_CLOSEST_SYNC:
        case MediaSource::ReadOptions::SEEK_CLOSEST:
          flags = SampleTable::kFlagClosest;
          break;
      }

      uint32_t classic_index = 0;
      if (track.fragment_samples.empty()) {
        const status_t err = track.movie.sample_table->FindSyncSampleNear(
            seek_time_us, &classic_index, flags);
        if (err != OK)
          return err;
        track.current_sample = classic_index;
      } else {
        const size_t classic_count = track.movie.sample_table->CountSamples();
        std::optional<std::pair<int64_t, size_t>> before, after;
        const auto consider = [&](int64_t pts, size_t index) {
          if (pts <= seek_time_us && (!before || pts > before->first))
            before = {pts, index};
          if (pts >= seek_time_us && (!after || pts < after->first))
            after = {pts, index};
        };
        SampleInfo classic{};
        if (classic_count != 0 &&
            track.movie.sample_table->FindSyncSampleNear(
                seek_time_us, &classic_index, flags) == OK &&
            track.movie.sample_table->GetSampleInfo(classic_index, &classic) ==
                OK) {
          consider(classic.pts_us, classic_index);
        }
        for (size_t i = 0; i < track.fragment_samples.size(); ++i) {
          const auto& sample = track.fragment_samples[i];
          if (sample.is_sync)
            consider(sample.pts_us, classic_count + i);
        }
        if (!before && !after)
          return ERROR_END_OF_STREAM;
        const bool use_after =
            !before ||
            (after && (flags == SampleTable::kFlagAfter ||
                       (flags == SampleTable::kFlagClosest &&
                        static_cast<uint64_t>(after->first) -
                                static_cast<uint64_t>(seek_time_us) <
                            static_cast<uint64_t>(seek_time_us) -
                                static_cast<uint64_t>(before->first))));
        track.current_sample = use_after ? after->second : before->second;
      }
    }
  }

  SampleInfo info{};
  const size_t classic_count = track.movie.sample_table->CountSamples();
  if (track.current_sample < classic_count) {
    const status_t err =
        track.movie.sample_table->GetSampleInfo(track.current_sample, &info);
    if (err != OK)
      return err;
  } else {
    const size_t fragment_sample = track.current_sample - classic_count;
    if (fragment_sample >= track.fragment_samples.size())
      return ERROR_END_OF_STREAM;
    info = track.fragment_samples[fragment_sample];
  }

  const status_t err = isobmff::ReadIndexedSample(data_source_.get(), info,
                                                  *track.movie.meta, frame);
  if (err != OK)
    return err;

  AVE_LOG_IF(LS_VERBOSE, en_debug_log_)
      << "Mp4Demuxer frame: track=" << track_index
      << " sample=" << track.current_sample << " pts_us=" << info.pts_us
      << " dts_us=" << info.dts_us << " size=" << info.size
      << " sync=" << info.is_sync;

  track.current_sample++;

  return OK;
}

}  // namespace player
}  // namespace ave
