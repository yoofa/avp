/*
 * fragmented_mp4_parser.cc
 * Copyright (C) 2026 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "fragmented_mp4_parser.h"

#include <algorithm>
#include <bit>
#include <iterator>
#include <limits>
#include <span>
#include <vector>

#include "base/byte_utils.h"
#include "box_types.h"
#include "media/foundation/media_errors.h"

namespace ave::isobmff {
namespace {

using media::ERROR_IO;
using media::ERROR_MALFORMED;
using media::ERROR_UNSUPPORTED;

class BoxWords {
 public:
  explicit BoxWords(std::span<const uint8_t> bytes) : bytes_(bytes) {}

  bool ReadUInt32(uint32_t* value) {
    if (bytes_.size() < 4)
      return false;
    *value = base::U32_AT(bytes_.data());
    bytes_ = bytes_.subspan(4);
    return true;
  }

  bool ReadUInt64(uint64_t* value) {
    if (bytes_.size() < 8)
      return false;
    *value = base::U64_AT(bytes_.data());
    bytes_ = bytes_.subspan(8);
    return true;
  }

 private:
  std::span<const uint8_t> bytes_;
};

template <typename Visitor>
status_t VisitChildren(DataSourceBase* source,
                       const BoxHeader& parent,
                       Visitor visit) {
  const off64_t end = parent.offset + parent.size;
  for (off64_t offset = parent.data_offset(); offset < end;) {
    BoxHeader child{};
    if (end - offset < 8 || ReadBoxHeader(source, offset, &child) != OK ||
        child.size > end - offset) {
      return ERROR_MALFORMED;
    }
    const status_t err = visit(child);
    if (err != OK)
      return err;
    offset += child.size;
  }
  return OK;
}

bool ReadPayload(DataSourceBase* source,
                 const BoxHeader& box,
                 std::vector<uint8_t>& bytes) {
  bytes.resize(static_cast<size_t>(box.data_size()));
  return source->ReadAt(box.data_offset(), bytes.data(), bytes.size()) ==
         box.data_size();
}

int64_t TicksToUs(int64_t ticks, uint32_t timescale) {
  return ticks / timescale * 1'000'000 +
         ticks % timescale * 1'000'000 / timescale;
}

status_t IndexRun(DataSourceBase* source,
                  const BoxHeader& trun,
                  off64_t file_size,
                  off64_t base,
                  uint32_t duration,
                  uint32_t size,
                  uint32_t default_flags,
                  off64_t& offset,
                  uint64_t& decode_time,
                  FragmentTrack& track) {
  std::vector<uint8_t> bytes;
  if (trun.data_size() < 8 || !ReadPayload(source, trun, bytes))
    return ERROR_MALFORMED;
  BoxWords reader(bytes);
  uint32_t flags, count;
  if (!reader.ReadUInt32(&flags) || !reader.ReadUInt32(&count) ||
      (flags >> 24) > 1) {
    return ERROR_MALFORMED;
  }
  if (flags & 0x001) {
    uint32_t raw;
    if (!reader.ReadUInt32(&raw))
      return ERROR_MALFORMED;
    const int32_t delta = std::bit_cast<int32_t>(raw);
    if (delta > 0 && delta > file_size - base)
      return ERROR_MALFORMED;
    offset = base + delta;
  }
  uint32_t first_flags = default_flags;
  if ((flags & 0x004) && !reader.ReadUInt32(&first_flags))
    return ERROR_MALFORMED;

  for (uint32_t i = 0; i < count; ++i) {
    uint32_t sample_duration = duration;
    uint32_t sample_size = size;
    uint32_t sample_flags = i == 0 ? first_flags : default_flags;
    uint32_t composition = 0;
    if (((flags & 0x100) && !reader.ReadUInt32(&sample_duration)) ||
        ((flags & 0x200) && !reader.ReadUInt32(&sample_size)) ||
        ((flags & 0x400) && !reader.ReadUInt32(&sample_flags)) ||
        ((flags & 0x800) && !reader.ReadUInt32(&composition)) ||
        sample_size == 0 || offset < 0 || offset > file_size ||
        sample_size > file_size - offset) {
      return ERROR_MALFORMED;
    }
    // Leave room for a positive composition offset and the conversion to us.
    constexpr int64_t kMaxTicks =
        std::numeric_limits<int64_t>::max() / 1'000'000;
    if (decode_time > kMaxTicks - uint64_t{composition} - sample_duration)
      return ERROR_MALFORMED;
    if (track.timescale != 0) {
      const int64_t dts = static_cast<int64_t>(decode_time);
      const int64_t cts = (flags >> 24) == 1
                              ? int64_t{std::bit_cast<int32_t>(composition)}
                              : int64_t{composition};
      const auto scale = track.timescale;
      const int64_t dts_us = TicksToUs(dts, scale);
      track.samples.push_back({offset, sample_size, TicksToUs(dts + cts, scale),
                               dts_us,
                               TicksToUs(dts + sample_duration, scale) - dts_us,
                               (sample_flags & 0x10000) == 0});
    }
    offset += sample_size;
    decode_time += sample_duration;
  }
  return OK;
}

status_t IndexTrackFragment(DataSourceBase* source,
                            const BoxHeader& traf,
                            off64_t moof_offset,
                            off64_t file_size,
                            off64_t& implicit_base,
                            std::map<uint32_t, FragmentTrack>& tracks) {
  BoxHeader tfhd{}, tfdt{};
  std::vector<BoxHeader> runs;
  const status_t err = VisitChildren(source, traf, [&](const BoxHeader& box) {
    if (box.type == FOURCC_tfhd)
      tfhd = box;
    if (box.type == FOURCC_tfdt)
      tfdt = box;
    if (box.type == FOURCC_trun)
      runs.push_back(box);
    return OK;
  });
  if (err != OK)
    return err;
  std::vector<uint8_t> bytes;
  if (tfhd.size == 0 || tfhd.data_size() < 8 || tfhd.data_size() > 32 ||
      !ReadPayload(source, tfhd, bytes)) {
    return ERROR_MALFORMED;
  }
  BoxWords reader(bytes);
  uint32_t flags, id;
  if (!reader.ReadUInt32(&flags) || !reader.ReadUInt32(&id) || id == 0)
    return ERROR_MALFORMED;
  auto& track = tracks[id];
  uint64_t base = (flags & 0x020000) ? moof_offset : implicit_base;
  uint32_t description = track.description;
  uint32_t duration = track.duration;
  uint32_t size = track.size;
  uint32_t sample_flags = track.flags;
  if (((flags & 0x001) && !reader.ReadUInt64(&base)) ||
      ((flags & 0x002) && !reader.ReadUInt32(&description)) ||
      ((flags & 0x008) && !reader.ReadUInt32(&duration)) ||
      ((flags & 0x010) && !reader.ReadUInt32(&size)) ||
      ((flags & 0x020) && !reader.ReadUInt32(&sample_flags)) ||
      base > static_cast<uint64_t>(file_size)) {
    return ERROR_MALFORMED;
  }
  if (track.timescale != 0 && description != 1)
    return ERROR_UNSUPPORTED;

  uint64_t decode_time = track.next_decode_time;
  if (tfdt.size != 0) {
    uint32_t version;
    if (tfdt.data_size() < 8 ||
        !source->GetUInt32(tfdt.data_offset(), &version)) {
      return ERROR_MALFORMED;
    }
    if ((version >> 24) == 1) {
      if (tfdt.data_size() < 12 ||
          !source->GetUInt64(tfdt.data_offset() + 4, &decode_time)) {
        return ERROR_MALFORMED;
      }
    } else {
      uint32_t time;
      if ((version >> 24) != 0 ||
          !source->GetUInt32(tfdt.data_offset() + 4, &time)) {
        return ERROR_MALFORMED;
      }
      decode_time = time;
    }
  }

  off64_t offset = static_cast<off64_t>(base);
  off64_t data_end = 0;
  for (const BoxHeader& run : runs) {
    const status_t run_result =
        IndexRun(source, run, file_size, static_cast<off64_t>(base), duration,
                 size, sample_flags, offset, decode_time, track);
    if (run_result != OK)
      return run_result;
    data_end = std::max(data_end, offset);
  }
  if (data_end > 0)
    implicit_base = data_end;
  track.next_decode_time = decode_time;
  return OK;
}

}  // namespace

status_t ReadFragmentDefaults(DataSourceBase* source,
                              const BoxHeader& mvex,
                              std::map<uint32_t, FragmentTrack>& tracks) {
  return VisitChildren(source, mvex, [&](const BoxHeader& box) -> status_t {
    if (box.type != FOURCC_trex)
      return OK;
    uint32_t id;
    if (box.data_size() < 24 ||
        !source->GetUInt32(box.data_offset() + 4, &id) || id == 0) {
      return ERROR_MALFORMED;
    }
    auto& track = tracks[id];
    if (!source->GetUInt32(box.data_offset() + 8, &track.description) ||
        !source->GetUInt32(box.data_offset() + 12, &track.duration) ||
        !source->GetUInt32(box.data_offset() + 16, &track.size) ||
        !source->GetUInt32(box.data_offset() + 20, &track.flags)) {
      return ERROR_IO;
    }
    return OK;
  });
}

status_t IndexMovieFragment(DataSourceBase* source,
                            const BoxHeader& moof,
                            off64_t file_size,
                            std::map<uint32_t, FragmentTrack>& tracks) {
  off64_t implicit_base = moof.offset;
  return VisitChildren(source, moof, [&](const BoxHeader& box) -> status_t {
    return box.type == FOURCC_traf
               ? IndexTrackFragment(source, box, moof.offset, file_size,
                                    implicit_base, tracks)
               : OK;
  });
}

status_t ValidateFragmentSamples(
    const std::map<uint32_t, FragmentTrack>& tracks,
    std::span<const BoxHeader> media_data) {
  for (const auto& [id, track] : tracks) {
    for (const auto& sample : track.samples) {
      const auto after =
          std::upper_bound(media_data.begin(), media_data.end(), sample.offset,
                           [](off64_t position, const BoxHeader& box) {
                             return position < box.data_offset();
                           });
      if (after == media_data.begin())
        return ERROR_MALFORMED;
      const auto& mdat = *std::prev(after);
      if (sample.size > mdat.offset + mdat.size - sample.offset)
        return ERROR_MALFORMED;
    }
  }
  return OK;
}

status_t IndexMediaSegment(DataSourceBase* source,
                           std::map<uint32_t, FragmentTrack>& tracks) {
  off64_t size = 0;
  if (source->GetSize(&size) != OK)
    return ERROR_IO;
  std::vector<BoxHeader> media_data;
  for (off64_t offset = 0; offset < size;) {
    BoxHeader box{};
    if (size - offset < 8 || ReadBoxHeader(source, offset, &box) != OK ||
        box.size > size - offset) {
      return ERROR_MALFORMED;
    }
    if (box.type == FOURCC_moof) {
      const status_t err = IndexMovieFragment(source, box, size, tracks);
      if (err != OK)
        return err;
    } else if (box.type == FOURCC_mdat) {
      media_data.push_back(box);
    }
    offset += box.size;
  }
  return ValidateFragmentSamples(tracks, media_data);
}

}  // namespace ave::isobmff
