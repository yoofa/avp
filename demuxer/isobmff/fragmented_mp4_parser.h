/*
 * fragmented_mp4_parser.h
 * Copyright (C) 2026 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef DEMUXER_ISOBMFF_FRAGMENTED_MP4_PARSER_H_
#define DEMUXER_ISOBMFF_FRAGMENTED_MP4_PARSER_H_

#include <cstdint>
#include <map>
#include <span>
#include <vector>

#include "box_reader.h"
#include "sample_table.h"

namespace ave::isobmff {

struct FragmentTrack {
  uint32_t timescale = 0;
  uint32_t description = 1;
  uint32_t duration = 0;
  uint32_t size = 0;
  uint32_t flags = 0;
  uint64_t next_decode_time = 0;
  std::vector<SampleInfo> samples;
};

status_t ReadFragmentDefaults(DataSourceBase* source,
                              const BoxHeader& mvex,
                              std::map<uint32_t, FragmentTrack>& tracks);

// Indexes metadata only. Sample payloads are read by Mp4Demuxer on demand.
status_t IndexMovieFragment(DataSourceBase* source,
                            const BoxHeader& moof,
                            off64_t file_size,
                            std::map<uint32_t, FragmentTrack>& tracks);

status_t ValidateFragmentSamples(
    const std::map<uint32_t, FragmentTrack>& tracks,
    std::span<const BoxHeader> media_data);

// Offsets for streaming segments are relative to the segment data source.
status_t IndexMediaSegment(DataSourceBase* source,
                           std::map<uint32_t, FragmentTrack>& tracks);

}  // namespace ave::isobmff

#endif  // DEMUXER_ISOBMFF_FRAGMENTED_MP4_PARSER_H_
