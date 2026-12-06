/*
 * movie_parser.h
 * Copyright (C) 2026 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef DEMUXER_ISOBMFF_MOVIE_PARSER_H_
#define DEMUXER_ISOBMFF_MOVIE_PARSER_H_

#include <map>
#include <memory>
#include <vector>

#include "fragmented_mp4_parser.h"
#include "media/foundation/media_frame.h"
#include "media/foundation/media_meta.h"

namespace ave::isobmff {

struct MovieTrack {
  std::shared_ptr<media::MediaMeta> meta;
  std::unique_ptr<SampleTable> sample_table;
  uint32_t id = 0;
  uint32_t timescale = 0;
  int64_t duration_us = 0;
  media::MediaType media_type = media::MediaType::UNKNOWN;
};

struct Movie {
  std::vector<MovieTrack> tracks;
  std::map<uint32_t, FragmentTrack> fragment_defaults;
};

// File consumers keep the regular sample tables. Segment consumers only keep
// track descriptions and fragment defaults, independent of init byte storage.
status_t ParseMovie(DataSourceBase* source,
                    const BoxHeader& moov,
                    bool read_sample_tables,
                    Movie& movie);
status_t ParseInitializationSegment(DataSourceBase* source, Movie& movie);

status_t ReadIndexedSample(DataSourceBase* source,
                           const SampleInfo& sample,
                           const media::MediaMeta& format,
                           std::shared_ptr<media::MediaFrame>& frame);

}  // namespace ave::isobmff

#endif  // DEMUXER_ISOBMFF_MOVIE_PARSER_H_
