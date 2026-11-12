/*
 * demuxer.h
 * Copyright (C) 2022 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef DEMUXER_H
#define DEMUXER_H

#include <memory>
#include <optional>
#include <string>

#include "base/data_source/data_source.h"
#include "media/foundation/media_meta.h"
#include "media/foundation/media_source.h"

namespace ave {
namespace player {

using ave::base::DataSource;
using ave::media::MediaMeta;
using ave::media::MediaSource;

struct DemuxerSniffResult {
  std::string container_mime_type;
};

class Demuxer {
 public:
  explicit Demuxer(std::shared_ptr<DataSource>(data_source))
      : data_source_(std::move(data_source)) {}
  virtual ~Demuxer() = default;

  virtual status_t GetFormat(std::shared_ptr<MediaMeta>& format) = 0;

  virtual size_t GetTrackCount() = 0;

  virtual status_t GetTrackFormat(std::shared_ptr<MediaMeta>& format,
                                  size_t trackIndex) = 0;

  virtual std::shared_ptr<MediaSource> GetTrack(size_t trackIndex) = 0;

  virtual const char* name() = 0;

  // Demuxers with a shared read cursor reposition all tracks on a single seek.
  // After seeking on video, GenericSource can read audio from that same cursor.
  virtual bool SeekAffectsAllTracks() const { return false; }

 protected:
  std::shared_ptr<DataSource> data_source_;
};

}  // namespace player
}  // namespace ave

#endif /* !DEMUXER_H */
