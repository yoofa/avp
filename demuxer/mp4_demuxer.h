/*
 * mp4_demuxer.h
 * Copyright (C) 2026 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef DEMUXER_MP4_DEMUXER_H_
#define DEMUXER_MP4_DEMUXER_H_

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "base/data_source/data_source.h"
#include "media/foundation/media_frame.h"
#include "media/foundation/media_meta.h"
#include "media/foundation/media_source.h"

#include "../api/demuxer/demuxer.h"
#include "isobmff/movie_parser.h"

namespace ave {
namespace player {

using ave::base::DataSource;
using ave::media::MediaFrame;
using ave::media::MediaMeta;
using ave::media::MediaSource;

class Mp4Demuxer : public Demuxer {
 public:
  explicit Mp4Demuxer(std::shared_ptr<DataSource> data_source);
  ~Mp4Demuxer() override;

  static std::optional<DemuxerSniffResult> Sniff(
      const std::shared_ptr<DataSource>& data_source);
  static std::vector<std::string> SupportedContainerMimeTypes();

  // Demuxer interface
  status_t GetFormat(std::shared_ptr<MediaMeta>& format) override;
  size_t GetTrackCount() override;
  status_t GetTrackFormat(std::shared_ptr<MediaMeta>& format,
                          size_t track_index) override;
  std::shared_ptr<MediaSource> GetTrack(size_t track_index) override;
  const char* name() override;

  // Called by factory after construction.
  status_t Init();

 private:
  friend struct Mp4Source;

  struct Track {
    isobmff::MovieTrack movie;
    std::vector<isobmff::SampleInfo> fragment_samples;
    size_t current_sample = 0;
  };

  status_t ParseBoxes(off64_t file_size);

  // Read a sample for a track
  status_t ReadSample(size_t track_index,
                      std::shared_ptr<MediaFrame>& frame,
                      const MediaSource::ReadOptions* options);

  std::shared_ptr<MediaMeta> source_format_;
  std::vector<Track> tracks_;
  std::mutex mutex_;
  const bool en_debug_log_;
  bool initialized_ = false;
};

// MediaSource implementation for individual Mp4 tracks.
struct Mp4Source : public MediaSource {
  Mp4Source(Mp4Demuxer* demuxer,
            size_t track_index,
            std::shared_ptr<MediaMeta> format);
  ~Mp4Source() override = default;

  status_t Start(std::shared_ptr<ave::media::Message> params) override;
  status_t Stop() override;
  std::shared_ptr<MediaMeta> GetFormat() override;
  status_t Read(std::shared_ptr<MediaFrame>& frame,
                const ReadOptions* options) override;

 private:
  Mp4Demuxer* demuxer_;
  size_t track_index_;
  std::shared_ptr<MediaMeta> format_;
  bool started_ = false;
};

}  // namespace player
}  // namespace ave

#endif  // DEMUXER_MP4_DEMUXER_H_
