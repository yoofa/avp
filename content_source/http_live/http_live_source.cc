/*
 * http_live_source.cc
 * Copyright (C) 2026 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "http_live_source.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

#include "base/ave_config.h"
#include "base/data_source/data_source.h"
#include "base/logging.h"
#include "base/time_utils.h"
#include "base/units/time_delta.h"
#include "base/units/timestamp.h"
#include "media/foundation/media_mimes.h"
#include "media/modules/mpeg2ts/packet_source.h"
#include "media/modules/mpeg2ts/ts_parser.h"
#include "media/subtitle/cea_caption.h"
#include "media/subtitle/subtitle.h"

namespace ave {
namespace player {

namespace {

// Keep enough decoded access units in the content source to absorb one HLS
// segment fetch and parser burst. This is deliberately expressed in media
// time, not frame count, because AAC and video have very different AU rates.
constexpr int64_t kMinBufferedDurationUs = 4'000'000;
constexpr int64_t kDefaultVideoFrameDurationUs = 33'333;

struct TsPacketLayout {
  size_t sync_offset = 0;
  size_t packet_stride = 188;
};

constexpr size_t kTsPacketSize = 188;
constexpr size_t kM2tsPacketSize = 192;
constexpr size_t kTsSniffPacketCount = 5;
constexpr size_t kMaxTsSyncOffset = kM2tsPacketSize - 1;
constexpr size_t kMaxTsPacketSpacing = 204;
constexpr size_t kResyncProbeSize = kTsPacketSize + 512;
constexpr size_t kResyncAdvance = 256;

class MemoryDataSource : public DataSource {
 public:
  MemoryDataSource(std::string uri, std::vector<uint8_t> data)
      : uri_(std::move(uri)), data_(std::move(data)) {}

  status_t InitCheck() const override { return OK; }

  ssize_t Read(void* data, size_t size) override {
    const ssize_t bytes_read = ReadAt(position_, data, size);
    if (bytes_read > 0) {
      position_ += bytes_read;
    }
    return bytes_read;
  }

  ssize_t ReadAt(off64_t offset, void* data, size_t size) override {
    if (offset < 0 || static_cast<size_t>(offset) >= data_.size()) {
      return 0;
    }
    const size_t available = data_.size() - static_cast<size_t>(offset);
    const size_t to_copy = std::min(size, available);
    if (to_copy > 0) {
      std::memcpy(data, data_.data() + offset, to_copy);
    }
    return static_cast<ssize_t>(to_copy);
  }

  ssize_t Seek(off64_t position, int whence) override {
    off64_t target = position_;
    switch (whence) {
      case SEEK_SET:
        target = position;
        break;
      case SEEK_CUR:
        target = position_ + position;
        break;
      case SEEK_END:
        target = static_cast<off64_t>(data_.size()) + position;
        break;
      default:
        return BAD_VALUE;
    }

    if (target < 0) {
      return BAD_VALUE;
    }

    position_ = std::min<off64_t>(target, static_cast<off64_t>(data_.size()));
    return position_;
  }

  status_t GetPosition(off64_t* position) override {
    if (!position) {
      return BAD_VALUE;
    }
    *position = position_;
    return OK;
  }

  status_t GetSize(off64_t* size) override {
    if (!size) {
      return BAD_VALUE;
    }
    *size = static_cast<off64_t>(data_.size());
    return OK;
  }

  std::string GetUri() override { return uri_; }

  int32_t Flags() override { return kSeekable; }

 private:
  std::string uri_;
  std::vector<uint8_t> data_;
  off64_t position_ = 0;
};

using HttpHeaders = std::unordered_map<std::string, std::string>;

status_t FetchBytes(const std::shared_ptr<HTTPProvider>& provider,
                    const HttpHeaders& headers,
                    const std::string& url,
                    off64_t offset,
                    int64_t length,
                    std::vector<uint8_t>& data,
                    size_t limit) {
  if (!provider) {
    return NO_INIT;
  }
  if (offset < 0 || (length > 0 && std::cmp_greater(length, limit))) {
    return BAD_VALUE;
  }
  auto connection = provider->CreateConnection();
  if (!connection || !connection->Connect(url.c_str(), headers)) {
    return UNKNOWN_ERROR;
  }

  if (length > 0) {
    data.reserve(static_cast<size_t>(length));
  } else {
    const off64_t size = connection->GetSize();
    if (size > offset && std::cmp_less_equal(size - offset, limit)) {
      data.reserve(static_cast<size_t>(size - offset));
    }
  }

  data.clear();
  std::array<uint8_t, 32 * 1024> chunk{};
  off64_t read_offset = offset;
  int64_t remaining = length;
  for (;;) {
    size_t request_size = chunk.size();
    if (remaining == 0) {
      break;
    }
    if (remaining > 0) {
      request_size =
          std::min<size_t>(request_size, static_cast<size_t>(remaining));
    }

    ssize_t bytes_read =
        connection->ReadAt(read_offset, chunk.data(), request_size);
    if (bytes_read < 0) {
      connection->Disconnect();
      return UNKNOWN_ERROR;
    }
    if (bytes_read == 0) {
      break;
    }
    if (std::cmp_greater(bytes_read, limit - data.size()) ||
        read_offset > std::numeric_limits<off64_t>::max() - bytes_read) {
      connection->Disconnect();
      return media::ERROR_OUT_OF_RANGE;
    }
    data.insert(data.end(), chunk.begin(), chunk.begin() + bytes_read);
    read_offset += bytes_read;
    if (remaining > 0) {
      remaining -= bytes_read;
    }
  }
  connection->Disconnect();

  if (length > 0 && std::cmp_less(data.size(), length)) {
    AVE_LOG(LS_ERROR) << "HttpLiveSource short read: url=" << url
                      << " offset=" << offset << " length=" << length
                      << " actual=" << data.size();
    return UNKNOWN_ERROR;
  }
  return OK;
}

media::CodecId CaptionVideoCodec(const media::MediaMeta& format) {
  if (format.mime() == media::MEDIA_MIMETYPE_VIDEO_AVC) {
    return media::CodecId::AVE_CODEC_ID_H264;
  }
  if (format.mime() == media::MEDIA_MIMETYPE_VIDEO_HEVC) {
    return media::CodecId::AVE_CODEC_ID_HEVC;
  }
  return media::CodecId::AVE_CODEC_ID_NONE;
}

std::shared_ptr<media::MediaFrame> ReadCaptionPacket(
    const media::MediaFrame& video,
    media::CodecId codec,
    size_t nal_length_size) {
  auto bytes = media::ExtractCeaCaptions({video.data(), video.size()}, codec,
                                         nal_length_size);
  if (bytes.empty()) {
    return {};
  }
  auto packet = media::MediaFrame::CreateSharedAsCopy(
      bytes.data(), bytes.size(), MediaType::SUBTITLE);
  packet->meta()->SetPts(video.meta()->pts());
  return packet;
}

std::shared_ptr<media::MediaMeta> CloneMeta(
    const std::shared_ptr<media::MediaMeta>& meta) {
  return meta ? std::make_shared<media::MediaMeta>(*meta) : nullptr;
}

bool HasSyncPattern(const uint8_t* data,
                    size_t size,
                    size_t sync_offset,
                    size_t packet_size) {
  const size_t required =
      sync_offset + (kTsSniffPacketCount - 1) * packet_size + 1;
  if (size < required) {
    return false;
  }

  for (size_t i = 0; i < kTsSniffPacketCount; ++i) {
    if (data[sync_offset + i * packet_size] != 0x47) {
      return false;
    }
  }
  return true;
}

bool SniffTsSegment(const std::shared_ptr<DataSource>& data_source,
                    TsPacketLayout* layout) {
  if (!data_source || !layout) {
    return false;
  }

  std::array<uint8_t, kMaxTsSyncOffset + kTsSniffPacketCount * kM2tsPacketSize>
      probe = {};
  const ssize_t bytes_read = data_source->ReadAt(0, probe.data(), probe.size());
  if (std::cmp_less(bytes_read, kTsPacketSize * kTsSniffPacketCount)) {
    return false;
  }

  for (size_t sync_offset = 0; sync_offset <= kMaxTsSyncOffset; ++sync_offset) {
    if (HasSyncPattern(probe.data(), bytes_read, sync_offset, kTsPacketSize)) {
      layout->sync_offset = sync_offset;
      layout->packet_stride = kTsPacketSize;
      return true;
    }

    if (HasSyncPattern(probe.data(), bytes_read, sync_offset,
                       kM2tsPacketSize)) {
      layout->sync_offset = sync_offset;
      layout->packet_stride = kM2tsPacketSize;
      return true;
    }
  }

  return false;
}

bool LooksLikePacketStart(const uint8_t* data, size_t size, size_t candidate) {
  if (candidate >= size || data[candidate] != 0x47) {
    return false;
  }

  if (candidate + kTsPacketSize >= size) {
    return true;
  }

  for (size_t delta = kTsPacketSize; delta <= kMaxTsPacketSpacing; ++delta) {
    const size_t next = candidate + delta;
    if (next < size && data[next] == 0x47) {
      return true;
    }
  }

  return false;
}

bool IsTsTrackFormatReady(const std::shared_ptr<media::MediaMeta>& format) {
  if (!format || format->mime().empty()) {
    return false;
  }

  if (format->mime() == media::MEDIA_MIMETYPE_VIDEO_AVC) {
    return format->private_data() && format->width() > 0 &&
           format->height() > 0;
  }

  if (format->mime() == media::MEDIA_MIMETYPE_AUDIO_AAC) {
    return format->private_data() && format->sample_rate() > 0;
  }

  return true;
}

class TsSegmentExtractor {
 public:
  explicit TsSegmentExtractor(std::shared_ptr<DataSource> data_source)
      : data_source_(std::move(data_source)) {}

  status_t Parse() {
    if (!SniffTsSegment(data_source_, &layout_)) {
      return media::ERROR_UNSUPPORTED;
    }

    parser_ = std::make_unique<media::mpeg2ts::TSParser>();
    offset_ = static_cast<off64_t>(layout_.sync_offset);

    for (;;) {
      const status_t err = FeedMore();
      MaybeAddTrack(media::mpeg2ts::TSParser::VIDEO);
      MaybeAddTrack(media::mpeg2ts::TSParser::AUDIO);

      if (err == media::ERROR_END_OF_STREAM) {
        break;
      }
      if (err != OK) {
        return err;
      }
    }

    MaybeAddTrack(media::mpeg2ts::TSParser::VIDEO);
    MaybeAddTrack(media::mpeg2ts::TSParser::AUDIO);

    return audio_source_ || video_source_
               ? static_cast<status_t>(OK)
               : static_cast<status_t>(media::ERROR_UNSUPPORTED);
  }

  std::shared_ptr<media::mpeg2ts::PacketSource> GetSource(
      MediaType media_type) const {
    switch (media_type) {
      case MediaType::AUDIO:
        return audio_source_;
      case MediaType::VIDEO:
        return video_source_;
      default:
        return nullptr;
    }
  }

  std::optional<int64_t> FirstPtsUs() const {
    if (parser_->PTSTimeDeltaEstablished()) {
      return parser_->GetFirstPTSTimeUs();
    }
    return {};
  }

 private:
  void SignalParserEOS(status_t result) {
    if (!eos_signaled_ && parser_) {
      parser_->SignalEOS(result);
      eos_signaled_ = true;
    }
  }

  void MaybeAddTrack(media::mpeg2ts::TSParser::SourceType type) {
    auto& track =
        type == media::mpeg2ts::TSParser::AUDIO ? audio_source_ : video_source_;
    if (track || !parser_) {
      return;
    }

    auto source = parser_->GetSource(type);
    if (!source || !IsTsTrackFormatReady(source->GetFormat())) {
      return;
    }

    track = std::move(source);
  }

  status_t FeedMore() {
    if (eos_signaled_) {
      return media::ERROR_END_OF_STREAM;
    }

    std::array<uint8_t, kResyncProbeSize> probe{};
    std::array<uint8_t, kTsPacketSize> packet{};

    for (;;) {
      const ssize_t probe_read =
          data_source_->ReadAt(offset_, probe.data(), probe.size());
      if (std::cmp_less(probe_read, kTsPacketSize)) {
        const status_t final_result =
            probe_read < 0 ? static_cast<status_t>(probe_read)
                           : static_cast<status_t>(media::ERROR_END_OF_STREAM);
        SignalParserEOS(final_result);
        return final_result;
      }

      bool found_candidate = false;
      const size_t limit = static_cast<size_t>(probe_read) - kTsPacketSize + 1;
      for (size_t candidate = 0; candidate < limit; ++candidate) {
        if (!LooksLikePacketStart(probe.data(), static_cast<size_t>(probe_read),
                                  candidate)) {
          continue;
        }

        const off64_t packet_offset = offset_ + static_cast<off64_t>(candidate);
        const ssize_t bytes_read =
            data_source_->ReadAt(packet_offset, packet.data(), packet.size());
        if (std::cmp_less(bytes_read, packet.size())) {
          const status_t final_result =
              bytes_read < 0
                  ? static_cast<status_t>(bytes_read)
                  : static_cast<status_t>(media::ERROR_END_OF_STREAM);
          SignalParserEOS(final_result);
          return final_result;
        }

        media::mpeg2ts::TSParser::SyncEvent event(packet_offset);
        const status_t err =
            parser_->FeedTSPacket(packet.data(), packet.size(), &event);
        if (err == media::ERROR_MALFORMED) {
          offset_ = packet_offset + 1;
          found_candidate = true;
          break;
        }

        offset_ = packet_offset + static_cast<off64_t>(layout_.packet_stride);
        if (err != OK) {
          SignalParserEOS(err);
        }
        return err;
      }

      if (found_candidate) {
        continue;
      }

      if (std::cmp_less(probe_read, sizeof(probe))) {
        SignalParserEOS(media::ERROR_END_OF_STREAM);
        return media::ERROR_END_OF_STREAM;
      }

      offset_ += kResyncAdvance;
    }
  }

  std::shared_ptr<DataSource> data_source_;
  std::unique_ptr<media::mpeg2ts::TSParser> parser_;
  std::shared_ptr<media::mpeg2ts::PacketSource> audio_source_;
  std::shared_ptr<media::mpeg2ts::PacketSource> video_source_;
  TsPacketLayout layout_;
  off64_t offset_ = 0;
  bool eos_signaled_ = false;
};

}  // namespace

class HttpLiveSource::SubtitleLoader {
 public:
  struct Request {
    std::shared_ptr<PacketSource> packets;
    std::weak_ptr<Notify> callback;
    std::string uri;
    HttpHeaders headers;
    int64_t position_us = 0;
    int64_t horizon_us = 0;
    std::map<int64_t, TimestampAnchor> anchors;
    std::optional<int64_t> program_date_origin_us;
  };

  explicit SubtitleLoader(std::shared_ptr<HTTPProvider> provider)
      : provider_(std::move(provider)),
        worker_([this](std::stop_token stop) { Run(stop); }) {}

  void RequestLoad(Request request) {
    {
      std::scoped_lock lock(mutex_);
      pending_ = std::move(request);
    }
    wake_.notify_one();
  }

 private:
  struct State {
    std::shared_ptr<PacketSource> packets;
    http_live::Playlist playlist;
    size_t index = 0;
    int64_t segment_start_us = 0;
    int64_t refresh_us = 0;
    http_live::InitSegmentInfo init_segment;
    isobmff::Movie movie;
    std::string webvtt_header;
  };

  bool IsCurrent(const Request& request, std::stop_token stop) {
    std::scoped_lock lock(mutex_);
    return !stop.stop_requested() &&
           (!pending_ || pending_->packets == request.packets);
  }

  status_t Refresh(const Request& request, State& state) {
    constexpr size_t kMaxPlaylistBytes = 2 * 1024 * 1024;
    std::vector<uint8_t> bytes;
    const auto fetched = FetchBytes(provider_, request.headers, request.uri, 0,
                                    -1, bytes, kMaxPlaylistBytes);
    if (fetched != OK || bytes.empty()) {
      return fetched != OK ? fetched : BAD_VALUE;
    }
    http_live::Playlist playlist;
    const auto parsed = http_live::ParsePlaylist(
        request.uri,
        {reinterpret_cast<const char*>(bytes.data()), bytes.size()}, playlist);
    if (parsed != OK || playlist.is_master || playlist.is_encrypted) {
      return parsed != OK ? parsed
                          : static_cast<status_t>(media::ERROR_UNSUPPORTED);
    }
    if (!state.playlist.segments.empty()) {
      // Continue from the same sequence when a live rendition slides.
      const int64_t next =
          state.playlist.media_sequence + static_cast<int64_t>(state.index);
      const int64_t delta = next - playlist.media_sequence;
      if (delta < 0 && state.playlist.target_duration_us > 0) {
        state.segment_start_us -= delta * state.playlist.target_duration_us;
      }
      state.index = static_cast<size_t>(std::max<int64_t>(0, delta));
    }
    if (playlist.is_live && request.program_date_origin_us &&
        state.index <= playlist.segments.size()) {
      int64_t elapsed_us = 0;
      int64_t index_offset_us = 0;
      std::optional<int64_t> wall_origin_us;
      for (size_t i = 0; i < playlist.segments.size(); ++i) {
        const auto& segment = playlist.segments[i];
        if (!wall_origin_us && segment.program_date_time_us) {
          wall_origin_us = *segment.program_date_time_us - elapsed_us;
        }
        if (i < state.index) {
          index_offset_us += segment.duration_us;
        }
        elapsed_us += segment.duration_us;
      }
      if (wall_origin_us) {
        state.segment_start_us =
            *wall_origin_us - *request.program_date_origin_us + index_offset_us;
      }
    }
    state.refresh_us =
        base::TimeMicros() +
        std::max<int64_t>(500'000, playlist.target_duration_us / 2);
    state.playlist = std::move(playlist);
    return OK;
  }

  static int64_t TimestampOffset(const Request& request,
                                 int64_t segment_start_us,
                                 std::optional<media::WebVttTimestampMap> map) {
    constexpr int64_t kWrapUs = (int64_t{1} << 33) * 100 / 9;
    auto it = request.anchors.upper_bound(segment_start_us);
    if (it == request.anchors.begin()) {
      return map ? map->transport_us - map->local_us : 0;
    }
    const auto& anchor = std::prev(it)->second;
    if (!anchor.is_mpeg_ts || !map) {
      return anchor.media_us - anchor.transport_us -
             (map ? map->local_us - map->transport_us : 0);
    }
    // MPEGTS wraps every 2^33 ticks. Unwrap near the current segment
    // because a live presentation can outlast half the wrap interval.
    const int64_t expected_transport_us =
        anchor.transport_us + (segment_start_us - anchor.media_us);
    int64_t delta = (map->transport_us - expected_transport_us) % kWrapUs;
    if (delta < -kWrapUs / 2) {
      delta += kWrapUs;
    } else if (delta > kWrapUs / 2) {
      delta -= kWrapUs;
    }
    return segment_start_us + delta - map->local_us;
  }

  static bool IsWebVtt(std::string_view text) {
    return text.starts_with("WEBVTT") || text.starts_with("\xef\xbb\xbfWEBVTT");
  }

  status_t LoadSegment(const Request& request,
                       State& state,
                       const http_live::MediaPlaylistSegment& segment) {
    constexpr size_t kMaxSubtitleBytes = 8 * 1024 * 1024;
    std::vector<uint8_t> bytes;
    const auto fetch = [&](const auto& item, std::vector<uint8_t>& data) {
      return FetchBytes(provider_, request.headers, item.uri,
                        std::max<int64_t>(0, item.byterange_offset),
                        item.byterange_length, data, kMaxSubtitleBytes);
    };
    if (state.init_segment != segment.init_segment) {
      state.movie = {};
      state.webvtt_header.clear();
      if (!segment.init_segment.uri.empty()) {
        std::vector<uint8_t> header_bytes;
        auto err = fetch(segment.init_segment, header_bytes);
        if (err != OK || header_bytes.empty()) {
          return err != OK ? err : BAD_VALUE;
        }
        const std::string_view header(
            reinterpret_cast<const char*>(header_bytes.data()),
            header_bytes.size());
        if (IsWebVtt(header)) {
          state.webvtt_header = header;
        } else {
          MemoryDataSource init(segment.init_segment.uri,
                                std::move(header_bytes));
          err = isobmff::ParseInitializationSegment(&init, state.movie);
          if (err != OK) {
            return err;
          }
        }
      }
      state.init_segment = segment.init_segment;
    }
    auto err = fetch(segment, bytes);
    if (err != OK || bytes.empty()) {
      return err;
    }
    if (!state.webvtt_header.empty() || state.init_segment.uri.empty()) {
      const std::string_view text(reinterpret_cast<const char*>(bytes.data()),
                                  bytes.size());
      std::string document;
      if (IsWebVtt(text)) {
        document = text;
      } else if (!state.webvtt_header.empty()) {
        document = state.webvtt_header;
        if (!document.ends_with("\n\n") && !document.ends_with("\r\n\r\n")) {
          document += document.ends_with('\n') ? "\n" : "\n\n";
        }
        document += text;
      } else {
        return media::ERROR_MALFORMED;
      }
      auto frame =
          media::MediaFrame::CreateShared(document.size(), MediaType::SUBTITLE);
      std::memcpy(frame->data(), document.data(), document.size());
      frame->meta()
          ->SetCodec(media::CodecId::AVE_CODEC_ID_WEBVTT)
          .SetPts(base::Timestamp::Micros(
              std::max<int64_t>(0, state.segment_start_us)))
          .SetDuration(base::TimeDelta::Micros(segment.duration_us));
      frame->meta()->sample_info()->other().subtitle_time_offset_us =
          TimestampOffset(request, state.segment_start_us,
                          media::ReadWebVttTimestampMap(document));
      return state.packets->QueueAccessunit(std::move(frame));
    }
    MemoryDataSource data(segment.uri, std::move(bytes));
    auto fragments = state.movie.fragment_defaults;
    err = isobmff::IndexMediaSegment(&data, fragments);
    if (err != OK) {
      return err;
    }
    const auto offset = TimestampOffset(request, state.segment_start_us, {});
    for (const auto& track : state.movie.tracks) {
      const auto fragment = fragments.find(track.id);
      if (track.meta->codec() != media::CodecId::AVE_CODEC_ID_TTML ||
          fragment == fragments.end()) {
        continue;
      }
      for (const auto& sample : fragment->second.samples) {
        std::shared_ptr<media::MediaFrame> frame;
        err = isobmff::ReadIndexedSample(&data, sample, *track.meta, frame);
        if (err != OK) {
          return err;
        }
        auto* meta = frame->meta();
        const int64_t start = sample.pts_us + offset;
        const int64_t end = start + sample.duration_us;
        if (end <= 0) {
          continue;
        }
        const int64_t clipped_start = std::max<int64_t>(0, start);
        meta->SetPts(base::Timestamp::Micros(clipped_start))
            .SetDuration(base::TimeDelta::Micros(end - clipped_start));
        meta->sample_info()->other().subtitle_time_offset_us = offset;
        state.packets->QueueAccessunit(std::move(frame));
      }
    }
    return OK;
  }

  void Load(const Request& request, State& state, std::stop_token stop) {
    if (state.playlist.segments.empty() ||
        (state.index >= state.playlist.segments.size() &&
         state.playlist.is_live && base::TimeMicros() >= state.refresh_us)) {
      if (const auto err = Refresh(request, state); err != OK) {
        AVE_LOG(LS_WARNING) << "[SUBTITLE] HLS playlist read failed: " << err;
        return;
      }
    }
    while (state.index < state.playlist.segments.size() &&
           state.segment_start_us < request.horizon_us &&
           IsCurrent(request, stop)) {
      const auto& segment = state.playlist.segments[state.index++];
      const int64_t segment_end = state.segment_start_us + segment.duration_us;
      if (segment_end > request.position_us && !segment.gap) {
        const auto err = LoadSegment(request, state, segment);
        if (err != OK) {
          AVE_LOG(LS_WARNING) << "[SUBTITLE] HLS segment read failed: sequence="
                              << segment.sequence << " status=" << err;
        } else if (auto callback = request.callback.lock();
                   callback && IsCurrent(request, stop)) {
          callback->OnFetchData(MediaType::SUBTITLE);
        }
      }
      state.segment_start_us = segment_end;
    }
  }

  void Run(std::stop_token stop) {
    State state;
    for (;;) {
      Request request;
      {
        std::unique_lock lock(mutex_);
        if (!wake_.wait(lock, stop, [this] { return pending_.has_value(); })) {
          break;
        }
        request = std::move(*pending_);
        pending_.reset();
      }
      // A seek or selection installs a new queue. In-flight downloads can only
      // write to their old queue and never publish cues to the new selection.
      if (state.packets != request.packets) {
        state = {.packets = request.packets};
      }
      if (request.packets) {
        Load(request, state, stop);
      }
    }
  }

  const std::shared_ptr<HTTPProvider> provider_;
  std::mutex mutex_;
  std::condition_variable_any wake_;
  std::optional<Request> pending_;
  std::jthread worker_;
};

HttpLiveSource::HttpLiveSource(std::shared_ptr<HTTPProvider> http_provider)
    : http_provider_(std::move(http_provider)) {}

HttpLiveSource::~HttpLiveSource() {
  if (segment_loader_.joinable()) {
    segment_loader_.join();
  }
}

status_t HttpLiveSource::SetDataSource(
    const char* url,
    const std::unordered_map<std::string, std::string>& headers) {
  if (!url) {
    return BAD_VALUE;
  }
  std::scoped_lock lock(lock_);
  ResetLocked();
  master_url_ = url;
  headers_ = headers;
  return OK;
}

void HttpLiveSource::Prepare() {
  status_t err = OK;
  std::shared_ptr<Notify> callback;
  std::shared_ptr<media::MediaMeta> video_format;
  int32_t flags = FLAG_CAN_PAUSE;

  {
    std::scoped_lock lock(lock_);
    err = PrepareLocked();
    callback = notify();
    if (err == OK) {
      if (playlist_.is_live) {
        flags |= FLAG_DYNAMIC_DURATION;
      } else {
        flags |= FLAG_CAN_SEEK | FLAG_CAN_SEEK_BACKWARD | FLAG_CAN_SEEK_FORWARD;
      }
      const TrackState* video = FindTrackLocked(MediaType::VIDEO);
      if (video) {
        video_format = video->format;
      }
    }
  }

  if (!callback) {
    return;
  }
  if (err == OK) {
    callback->OnFlagsChanged(flags);
    if (video_format) {
      callback->OnVideoSizeChanged(video_format);
    }
  }
  callback->OnPrepared(err);
}

void HttpLiveSource::Start() {
  std::scoped_lock lock(lock_);
  started_ = true;
  dequeue_ready_.store(true, std::memory_order_release);
}

void HttpLiveSource::Stop() {
  std::scoped_lock lock(lock_);
  started_ = false;
  dequeue_ready_.store(false, std::memory_order_release);
  selected_subtitle_.reset();
  ResetSubtitleQueueLocked(0);
}

void HttpLiveSource::Pause() {
  std::scoped_lock lock(lock_);
  started_ = false;
  dequeue_ready_.store(false, std::memory_order_release);
}

void HttpLiveSource::Resume() {
  std::scoped_lock lock(lock_);
  started_ = true;
  dequeue_ready_.store(true, std::memory_order_release);
}

status_t HttpLiveSource::DequeueAccessUnit(
    MediaType track_type,
    std::shared_ptr<media::MediaFrame>& access_unit) {
  access_unit.reset();

  if (track_type != MediaType::SUBTITLE &&
      !dequeue_ready_.load(std::memory_order_acquire)) {
    return WOULD_BLOCK;
  }

  std::shared_ptr<PacketSource> packet_source;
  if (track_type == MediaType::AUDIO) {
    packet_source = std::atomic_load_explicit(&audio_packet_source_,
                                              std::memory_order_acquire);
  } else if (track_type == MediaType::SUBTITLE) {
    packet_source = std::atomic_load_explicit(&subtitle_packet_source_,
                                              std::memory_order_acquire);
  } else if (track_type == MediaType::VIDEO) {
    packet_source = std::atomic_load_explicit(&video_packet_source_,
                                              std::memory_order_acquire);
  }
  if (!packet_source) {
    return WOULD_BLOCK;
  }

  status_t result = OK;
  if (!packet_source->HasBufferAvailable(&result)) {
    return track_type != MediaType::SUBTITLE &&
                   dequeue_eos_.load(std::memory_order_acquire)
               ? static_cast<status_t>(media::ERROR_END_OF_STREAM)
               : static_cast<status_t>(WOULD_BLOCK);
  }

  return packet_source->DequeueAccessUnit(access_unit);
}

std::shared_ptr<media::MediaMeta> HttpLiveSource::GetFormat() {
  std::scoped_lock lock(lock_);
  return source_format_;
}

status_t HttpLiveSource::GetDuration(int64_t* duration_us) {
  if (!duration_us) {
    return BAD_VALUE;
  }
  std::scoped_lock lock(lock_);
  *duration_us = duration_us_;
  return duration_us_ >= 0 ? OK : INVALID_OPERATION;
}

size_t HttpLiveSource::GetTrackCount() const {
  std::scoped_lock lock(lock_);
  return tracks_.size() + subtitle_tracks_.size();
}

std::shared_ptr<media::MediaMeta> HttpLiveSource::GetTrackInfo(
    size_t track_index) const {
  std::scoped_lock lock(lock_);
  const auto av_track =
      std::ranges::find(tracks_, track_index, &TrackState::index);
  if (av_track != tracks_.end()) {
    return av_track->format;
  }
  const auto subtitle =
      std::ranges::find(subtitle_tracks_, track_index, &SubtitleTrack::index);
  return subtitle == subtitle_tracks_.end() ? nullptr : subtitle->format;
}

std::shared_ptr<media::MediaMeta> HttpLiveSource::GetTrackInfo(
    MediaType track_type) const {
  std::scoped_lock lock(lock_);
  if (track_type == MediaType::SUBTITLE) {
    return selected_subtitle_ ? subtitle_tracks_[*selected_subtitle_].format
                              : nullptr;
  }
  const TrackState* track = FindTrackLocked(track_type);
  return track ? track->format : nullptr;
}

status_t HttpLiveSource::SelectTrack(size_t track_index, bool select) {
  return SelectTrackAt(track_index, select, 0);
}

status_t HttpLiveSource::SelectTrackAt(size_t track_index,
                                       bool select,
                                       int64_t position_us) {
  std::scoped_lock lock(lock_);
  const auto subtitle =
      std::ranges::find(subtitle_tracks_, track_index, &SubtitleTrack::index);
  if (subtitle == subtitle_tracks_.end()) {
    return track_index < tracks_.size() + subtitle_tracks_.size()
               ? INVALID_OPERATION
               : BAD_VALUE;
  }
  const auto index = static_cast<size_t>(subtitle - subtitle_tracks_.begin());
  if (select) {
    selected_subtitle_ = index;
    if (!subtitle->uri.empty() && !subtitle_loader_) {
      subtitle_loader_ = std::make_unique<SubtitleLoader>(http_provider_);
    }
  } else if (selected_subtitle_ == index) {
    selected_subtitle_.reset();
  } else {
    return OK;
  }
  ResetSubtitleQueueLocked(position_us);
  if (select && subtitle->uri.empty()) {
    const auto queue = std::atomic_load(&subtitle_packet_source_);
    for (const auto& packet : caption_history_) {
      queue->QueueAccessunit(packet);
    }
  }
  RequestSubtitlesLocked();
  return OK;
}

void HttpLiveSource::ResetSubtitleQueueLocked(int64_t position_us) {
  subtitle_position_us_ = std::max<int64_t>(0, position_us);
  std::atomic_store_explicit(
      &subtitle_packet_source_,
      selected_subtitle_ ? std::make_shared<PacketSource>(
                               subtitle_tracks_[*selected_subtitle_].format)
                         : nullptr,
      std::memory_order_release);
  if (subtitle_loader_) {
    subtitle_loader_->RequestLoad({});
  }
}

void HttpLiveSource::RequestSubtitlesLocked() {
  if (!selected_subtitle_ ||
      subtitle_tracks_[*selected_subtitle_].uri.empty() ||
      primary_stream_.next_segment_start_time_us <= subtitle_position_us_) {
    return;
  }
  subtitle_loader_->RequestLoad({
      .packets = std::atomic_load_explicit(&subtitle_packet_source_,
                                           std::memory_order_acquire),
      .callback = notify(),
      .uri = subtitle_tracks_[*selected_subtitle_].uri,
      .headers = headers_,
      .position_us = subtitle_position_us_,
      .horizon_us = primary_stream_.next_segment_start_time_us,
      .anchors = subtitle_anchors_,
      .program_date_origin_us = program_date_origin_us_,
  });
}

status_t HttpLiveSource::SeekTo(int64_t seek_time_us, SeekMode mode) {
  {
    std::scoped_lock lock(lock_);
    if (playlist_.is_live || playlist_.segments.empty()) {
      return INVALID_OPERATION;
    }

    if (duration_us_ > 0) {
      seek_time_us = std::min(seek_time_us, duration_us_ - 1);
    }
    AVE_LOG_IF(LS_INFO, base::AveConfig::GetInstance().seek_logs_enabled())
        << "[ave_seek] HttpLiveSource seek: target_us=" << seek_time_us
        << " requested_mode=" << SeekModeToString(mode);

    for (auto& track : tracks_) {
      if (track.packet_source) {
        track.packet_source->Clear();
      }
      track.next_timestamp_us = -1;
      track.timestamp_segment_start_us = -1;
      track.timestamp_offset_us = 0;
    }

    caption_history_.clear();
    caption_probe_.ResetPacket();
    caption_preroll_pending_ =
        selected_subtitle_ && subtitle_tracks_[*selected_subtitle_].uri.empty();
    ResetSubtitleQueueLocked(seek_time_us);
    end_of_stream_ = false;
    dequeue_eos_.store(false, std::memory_order_release);
    bool found_segment = false;
    for (StreamState* stream : {&primary_stream_, &audio_stream_}) {
      if (!stream->active()) {
        continue;
      }

      stream->next_segment_sequence = stream->playlist.media_sequence;
      stream->next_segment_start_time_us = 0;
      stream->fragment_timestamp_offset_us.reset();
      stream->subtitle_anchor_set = false;

      int64_t accumulated_us = 0;
      bool stream_found_segment = false;
      for (const auto& segment : stream->playlist.segments) {
        if (accumulated_us + segment.duration_us > seek_time_us) {
          stream->next_segment_sequence = segment.sequence;
          stream->next_segment_start_time_us = accumulated_us;
          AVE_LOG_IF(LS_INFO,
                     base::AveConfig::GetInstance().seek_logs_enabled())
              << "[ave_seek] HttpLiveSource seek segment: stream="
              << (stream == &primary_stream_ ? "primary" : "audio")
              << " sequence=" << segment.sequence
              << " start_us=" << accumulated_us;
          stream_found_segment = true;
          found_segment = true;
          break;
        }
        accumulated_us += segment.duration_us;
      }

      if (!stream_found_segment) {
        stream->next_segment_sequence =
            stream->playlist.media_sequence +
            static_cast<int32_t>(stream->playlist.segments.size());
        stream->next_segment_start_time_us = accumulated_us;
      }
    }

    if (!found_segment) {
      end_of_stream_ = true;
      dequeue_eos_.store(true, std::memory_order_release);
      return media::ERROR_END_OF_STREAM;
    }
  }

  return FeedMoreESData();
}

bool HttpLiveSource::IsStreaming() const {
  std::scoped_lock lock(lock_);
  return primary_stream_.is_live() || audio_stream_.is_live();
}

status_t HttpLiveSource::FeedMoreESData() {
  // The decoder calls this from its input-buffer callback. Avoid waiting on
  // lock_ when the loader is fetching/parsing a segment under that lock.
  if (segment_load_in_progress_.load(std::memory_order_acquire)) {
    return OK;
  }

  std::scoped_lock lock(lock_);
  if (!prepared_) {
    return INVALID_OPERATION;
  }
  if (end_of_stream_) {
    return media::ERROR_END_OF_STREAM;
  }

  if (HasSufficientBufferedDataLocked()) {
    return OK;
  }

  // Loading a segment performs network I/O and complete TS parsing. Never do
  // that from a MediaCodec callback: once its small input/output buffer pool
  // empties, video falls behind the audio clock by the download duration.
  // The published PacketSources remain independently consumable while this
  // worker owns lock_ to append the next segment.
  if (segment_load_in_progress_.load(std::memory_order_relaxed)) {
    return OK;
  }
  segment_load_in_progress_.store(true, std::memory_order_release);
  segment_loader_ = std::jthread([this] { LoadMoreInBackground(); });
  return OK;
}

void HttpLiveSource::LoadMoreInBackground() {
  std::scoped_lock lock(lock_);
  if (!prepared_ || end_of_stream_) {
    segment_load_in_progress_.store(false, std::memory_order_release);
    return;
  }

  const status_t err = LoadMoreLocked();
  if (err != OK && err != WOULD_BLOCK && err != media::ERROR_END_OF_STREAM) {
    AVE_LOG(LS_ERROR) << "HttpLiveSource background segment load failed: "
                      << err;
  }
  segment_load_in_progress_.store(false, std::memory_order_release);
}

status_t HttpLiveSource::LoadMoreLocked() {
  bool any_active = false;
  bool all_eos = true;
  for (StreamState* stream : {&primary_stream_, &audio_stream_}) {
    if (!stream->active()) {
      continue;
    }
    any_active = true;
    status_t err = LoadNextSegmentLocked(*stream);
    if (err == OK || err == WOULD_BLOCK) {
      all_eos = false;
      continue;
    }
    if (err != media::ERROR_END_OF_STREAM) {
      return err;
    }
  }

  if (!any_active || all_eos) {
    end_of_stream_ = true;
    dequeue_eos_.store(true, std::memory_order_release);
    return media::ERROR_END_OF_STREAM;
  }
  return OK;
}

status_t HttpLiveSource::PrepareLocked() {
  if (!http_provider_) {
    return NO_INIT;
  }
  if (master_url_.empty()) {
    return BAD_VALUE;
  }

  if (prepared_) {
    prepared_ = false;
    end_of_stream_ = false;
    dequeue_eos_.store(false, std::memory_order_release);
    tracks_.clear();
    PublishTrackPacketSourceLocked(MediaType::AUDIO, nullptr);
    PublishTrackPacketSourceLocked(MediaType::VIDEO, nullptr);
    selected_subtitle_.reset();
    ResetSubtitleQueueLocked(0);
  }
  subtitle_tracks_.clear();
  caption_history_.clear();
  has_caption_tracks_ = false;
  discover_caption_tracks_ = true;
  caption_probe_ = {};
  caption_preroll_pending_ = false;
  subtitle_anchors_.clear();
  program_date_origin_us_.reset();

  status_t err = RefreshPlaylistLocked(true);
  if (err != OK) {
    return err;
  }

  for (StreamState* stream : {&primary_stream_, &audio_stream_}) {
    if (!stream->active()) {
      continue;
    }
    err = LoadNextSegmentLocked(*stream);
    if (err != OK && err != media::ERROR_END_OF_STREAM) {
      return err;
    }
  }

  return FinishPrepareLocked();
}

status_t HttpLiveSource::RefreshPlaylistLocked(bool initial) {
  if (!initial) {
    return RefreshStreamPlaylistLocked(primary_stream_, false);
  }

  primary_stream_ = StreamState();
  audio_stream_ = StreamState();

  std::string text;
  status_t err = FetchTextLocked(master_url_, text);
  if (err != OK) {
    return err;
  }

  http_live::Playlist parsed;
  err = http_live::ParsePlaylist(master_url_, text, parsed);
  if (err != OK) {
    return err;
  }
  if (parsed.is_encrypted) {
    return media::ERROR_UNSUPPORTED;
  }

  if (parsed.is_master) {
    const auto* variant = http_live::SelectPrimaryVariant(parsed);
    if (!variant) {
      return BAD_VALUE;
    }

    AVE_LOG(LS_INFO) << "HttpLiveSource selected variant: uri=" << variant->uri
                     << " bandwidth=" << variant->bandwidth_bps
                     << " codecs=" << variant->codecs;
    primary_stream_.playlist_url = variant->uri;
    err = RefreshStreamPlaylistLocked(primary_stream_, true);
    if (err != OK) {
      return err;
    }

    const auto add_subtitle = [&](const http_live::MediaRendition& rendition,
                                  media::CodecId codec, const char* mime,
                                  std::optional<uint64_t> service) {
      auto format = media::MediaMeta::CreatePtr(
          MediaType::SUBTITLE, media::MediaMeta::FormatType::kTrack);
      format->SetMime(mime).SetCodec(codec);
      auto& description = format->track_info()->description;
      description.id = service;
      description.title = rendition.name;
      if (!rendition.language.empty()) {
        description.language = rendition.language;
      }
      if (rendition.is_default) {
        description.disposition |= media::kTrackDefault;
      }
      if (rendition.is_forced) {
        description.disposition |= media::kTrackForced;
      }
      subtitle_tracks_.push_back(
          {.uri = rendition.uri, .format = std::move(format)});
    };
    if (!variant->subtitle_group_id.empty()) {
      const bool ttml = variant->codecs.find("stpp") != std::string::npos;
      for (const auto& rendition : parsed.subtitle_renditions) {
        if (rendition.group_id == variant->subtitle_group_id) {
          add_subtitle(rendition,
                       ttml ? media::CodecId::AVE_CODEC_ID_TTML
                            : media::CodecId::AVE_CODEC_ID_WEBVTT,
                       ttml ? "application/ttml+xml" : "text/vtt", {});
        }
      }
    }
    if (!variant->captions_group_id.empty() &&
        variant->captions_group_id != "NONE") {
      for (const auto& rendition : parsed.caption_renditions) {
        if (rendition.group_id != variant->captions_group_id) {
          continue;
        }
        std::string_view id = rendition.instream_id;
        const bool digital = id.starts_with("SERVICE");
        if (!digital && !id.starts_with("CC")) {
          continue;
        }
        id.remove_prefix(digital ? 7 : 2);
        unsigned service = 0;
        const auto* end = id.data() + id.size();
        const auto number = std::from_chars(id.data(), end, service);
        if (number.ec != std::errc{} || number.ptr != end || service == 0 ||
            service > (digital ? 63U : 4U)) {
          continue;
        }
        add_subtitle(rendition,
                     digital ? media::CodecId::AVE_CODEC_ID_EIA_708
                             : media::CodecId::AVE_CODEC_ID_EIA_608,
                     digital ? media::MEDIA_MIMETYPE_TEXT_CEA_708
                             : media::MEDIA_MIMETYPE_TEXT_CEA_608,
                     service);
        has_caption_tracks_ = true;
      }
    }
    discover_caption_tracks_ =
        !has_caption_tracks_ && variant->captions_group_id != "NONE";

    const auto* audio_rendition =
        http_live::SelectAudioRendition(parsed, variant->audio_group_id);
    if (audio_rendition) {
      audio_stream_.playlist_url = audio_rendition->uri;
      AVE_LOG(LS_INFO) << "HttpLiveSource selected audio rendition: uri="
                       << audio_rendition->uri
                       << " group_id=" << audio_rendition->group_id;
      err = RefreshStreamPlaylistLocked(audio_stream_, true);
      if (err != OK) {
        return err;
      }
    }
  } else {
    primary_stream_.playlist_url = master_url_;
    err = RefreshStreamPlaylistLocked(primary_stream_, true);
    if (err != OK) {
      return err;
    }
  }

  playlist_ = primary_stream_.playlist;
  if (audio_stream_.active()) {
    duration_us_ = std::max(primary_stream_.playlist.duration_us,
                            audio_stream_.playlist.duration_us);
    playlist_.is_live = playlist_.is_live || audio_stream_.playlist.is_live;
  } else {
    duration_us_ = playlist_.duration_us;
  }

  if (!source_format_) {
    source_format_ = media::MediaMeta::CreatePtr(
        MediaType::UNKNOWN, media::MediaMeta::FormatType::kTrack);
    source_format_->SetMime("application/x-mpegURL");
    source_format_->SetDuration(base::TimeDelta::Micros(duration_us_));
  } else {
    source_format_->SetDuration(base::TimeDelta::Micros(duration_us_));
  }

  return OK;
}

status_t HttpLiveSource::RefreshStreamPlaylistLocked(StreamState& stream,
                                                     bool initial) {
  if (stream.playlist_url.empty()) {
    return BAD_VALUE;
  }

  std::string text;
  status_t err = FetchTextLocked(stream.playlist_url, text);
  if (err != OK) {
    return err;
  }

  http_live::Playlist parsed;
  err = http_live::ParsePlaylist(stream.playlist_url, text, parsed);
  if (err != OK) {
    return err;
  }
  if (parsed.is_master || parsed.is_encrypted) {
    return media::ERROR_UNSUPPORTED;
  }
  if (initial) {
    stream.next_segment_sequence = parsed.media_sequence;
    stream.next_segment_start_time_us = 0;
  } else if (stream.next_segment_sequence < parsed.media_sequence) {
    stream.next_segment_sequence = parsed.media_sequence;
  }

  stream.playlist = std::move(parsed);

  if (!stream.playlist.is_live || stream.playlist.target_duration_us <= 0) {
    stream.next_playlist_refresh_time_us = 0;
  } else {
    stream.next_playlist_refresh_time_us =
        base::TimeMicros() +
        std::max<int64_t>(500000, stream.playlist.target_duration_us / 2);
  }
  return OK;
}

status_t HttpLiveSource::LoadNextSegmentLocked() {
  return LoadNextSegmentLocked(primary_stream_);
}

status_t HttpLiveSource::LoadNextSegmentLocked(StreamState& stream) {
  const int32_t first_sequence = stream.playlist.media_sequence;
  const int32_t last_sequence =
      first_sequence + static_cast<int32_t>(stream.playlist.segments.size());

  if (stream.next_segment_sequence < first_sequence) {
    stream.next_segment_sequence = first_sequence;
  }

  if (stream.next_segment_sequence >= last_sequence) {
    if (!stream.playlist.is_live) {
      return media::ERROR_END_OF_STREAM;
    }

    const int64_t now_us = base::TimeMicros();
    if (stream.next_playlist_refresh_time_us == 0 ||
        now_us >= stream.next_playlist_refresh_time_us) {
      status_t err = RefreshStreamPlaylistLocked(stream, false);
      if (err != OK) {
        return err;
      }
    }

    if (stream.next_segment_sequence >=
        stream.playlist.media_sequence +
            static_cast<int32_t>(stream.playlist.segments.size())) {
      return WOULD_BLOCK;
    }
  }

  const auto index = static_cast<size_t>(stream.next_segment_sequence -
                                         stream.playlist.media_sequence);
  if (index >= stream.playlist.segments.size()) {
    return WOULD_BLOCK;
  }

  const auto& segment = stream.playlist.segments[index];
  AVE_LOG(LS_VERBOSE) << "HttpLiveSource loading segment: sequence="
                      << segment.sequence << " uri=" << segment.uri
                      << " start_us=" << stream.next_segment_start_time_us
                      << " duration_us=" << segment.duration_us;
  const int32_t next_segment_sequence = stream.next_segment_sequence;
  const int64_t next_segment_start_time_us = stream.next_segment_start_time_us;
  stream.next_segment_sequence = segment.sequence + 1;
  stream.next_segment_start_time_us += segment.duration_us;

  if (&stream == &primary_stream_ &&
      std::exchange(caption_preroll_pending_, false) && index > 0 &&
      !segment.discontinuity) {
    const auto& previous = stream.playlist.segments[index - 1];
    if (!previous.gap && previous.duration_us <= 30'000'000) {
      (void)LoadSegmentLocked(stream, previous,
                              next_segment_start_time_us - previous.duration_us,
                              true);
    }
  }

  status_t err = LoadSegmentLocked(stream, segment, next_segment_start_time_us);
  if (err != OK) {
    stream.next_segment_sequence = next_segment_sequence;
    stream.next_segment_start_time_us = next_segment_start_time_us;
    return err;
  }
  if (&stream == &primary_stream_) {
    if (stream.is_live() && segment.program_date_time_us) {
      program_date_origin_us_ =
          *segment.program_date_time_us - next_segment_start_time_us;
    }
    RequestSubtitlesLocked();
  }
  return OK;
}

status_t HttpLiveSource::LoadSegmentLocked(
    StreamState& stream,
    const http_live::MediaPlaylistSegment& segment,
    int64_t segment_start_time_us,
    bool captions_only) {
  if (!captions_only && &stream == &primary_stream_ && has_caption_tracks_ &&
      segment.discontinuity) {
    auto marker = media::MediaFrame::CreateShared(0, MediaType::SUBTITLE);
    marker->meta()->SetPts(base::Timestamp::Micros(segment_start_time_us));
    QueueCaptionsLocked({std::move(marker)});
  }
  if (!segment.init_segment.uri.empty()) {
    return LoadFragmentedSegmentLocked(stream, segment, segment_start_time_us,
                                       captions_only);
  }

  std::vector<uint8_t> bytes;
  status_t err =
      segment.byterange_length > 0
          ? FetchUrlRangeLocked(segment.uri,
                                static_cast<off64_t>(segment.byterange_offset),
                                segment.byterange_length, bytes)
          : FetchUrlLocked(segment.uri, bytes);
  if (err != OK) {
    return err;
  }

  auto data_source =
      std::make_shared<MemoryDataSource>(segment.uri, std::move(bytes));
  err = LoadTsSegmentLocked(
      data_source, segment_start_time_us,
      !captions_only && &stream == &primary_stream_ &&
          !subtitle_tracks_.empty() &&
          (subtitle_anchors_.empty() || segment.discontinuity ||
           !stream.subtitle_anchor_set),
      captions_only);
  if (err == OK && !captions_only) {
    stream.subtitle_anchor_set = true;
  }
  return err;
}

status_t HttpLiveSource::LoadFragmentedSegmentLocked(
    StreamState& stream,
    const http_live::MediaPlaylistSegment& segment,
    int64_t segment_start_time_us,
    bool captions_only) {
  const auto& init = segment.init_segment;
  if (stream.init_segment != init) {
    std::vector<uint8_t> bytes;
    status_t err = init.byterange_length > 0
                       ? FetchUrlRangeLocked(init.uri, init.byterange_offset,
                                             init.byterange_length, bytes)
                       : FetchUrlLocked(init.uri, bytes);
    if (err != OK) {
      return err;
    }
    MemoryDataSource initialization(init.uri, std::move(bytes));
    isobmff::Movie movie;
    err = isobmff::ParseInitializationSegment(&initialization, movie);
    if (err != OK) {
      return err;
    }
    stream.init_movie = std::move(movie);
    stream.init_segment = init;
    stream.fragment_timestamp_offset_us.reset();
  }

  std::vector<uint8_t> bytes;
  status_t err =
      segment.byterange_length > 0
          ? FetchUrlRangeLocked(segment.uri, segment.byterange_offset,
                                segment.byterange_length, bytes)
          : FetchUrlLocked(segment.uri, bytes);
  if (err != OK) {
    return err;
  }

  MemoryDataSource media_segment(segment.uri, std::move(bytes));
  auto fragments = stream.init_movie.fragment_defaults;
  err = isobmff::IndexMediaSegment(&media_segment, fragments);
  if (err != OK) {
    return err;
  }

  struct SegmentTrack {
    std::shared_ptr<media::MediaMeta> format;
    std::vector<std::shared_ptr<media::MediaFrame>> frames;
  };
  std::vector<SegmentTrack> segment_tracks;
  int64_t first_dts_us = std::numeric_limits<int64_t>::max();
  for (const auto& description : stream.init_movie.tracks) {
    const auto fragment = fragments.find(description.id);
    if (fragment == fragments.end() || fragment->second.samples.empty()) {
      continue;
    }
    SegmentTrack track{.format = description.meta};
    const MediaType type = track.format->stream_type();
    if (type != MediaType::VIDEO && type != MediaType::AUDIO) {
      continue;
    }
    if (audio_stream_.active() &&
        ((&stream == &audio_stream_) != (type == MediaType::AUDIO))) {
      continue;
    }
    if (std::ranges::any_of(segment_tracks, [type](const SegmentTrack& item) {
          return item.format->stream_type() == type;
        })) {
      continue;
    }
    for (const auto& sample : fragment->second.samples) {
      std::shared_ptr<media::MediaFrame> frame;
      err = isobmff::ReadIndexedSample(&media_segment, sample, *track.format,
                                       frame);
      if (err != OK) {
        return err;
      }
      first_dts_us = std::min(first_dts_us, sample.dts_us);
      track.frames.push_back(std::move(frame));
    }
    segment_tracks.push_back(std::move(track));
  }
  if (segment_tracks.empty()) {
    return media::ERROR_MALFORMED;
  }

  // Keep a common timestamp offset for the rendition until its timeline
  // changes, preserving the original A/V offset and decode order.
  const auto offset =
      segment.discontinuity || !stream.fragment_timestamp_offset_us
          ? segment_start_time_us - first_dts_us
          : *stream.fragment_timestamp_offset_us;
  if (!captions_only &&
      (segment.discontinuity || !stream.fragment_timestamp_offset_us)) {
    stream.fragment_timestamp_offset_us = offset;
    if (&stream == &primary_stream_ && !subtitle_tracks_.empty()) {
      subtitle_anchors_[segment_start_time_us] = {
          .transport_us = first_dts_us,
          .media_us = segment_start_time_us,
          .is_mpeg_ts = false,
      };
    }
  }
  std::vector<std::shared_ptr<media::MediaFrame>> captions;
  for (auto& track : segment_tracks) {
    const MediaType type = track.format->stream_type();
    std::shared_ptr<PacketSource> packets;
    if (!captions_only) {
      err = EnsureTrackStateLocked(type, track.format);
      if (err != OK) {
        return err;
      }
      packets = FindTrackLocked(type)->packet_source;
    }
    const auto codec = (has_caption_tracks_ || discover_caption_tracks_)
                           ? CaptionVideoCodec(*track.format)
                           : media::CodecId::AVE_CODEC_ID_NONE;
    size_t length_size = 0;
    if (codec != media::CodecId::AVE_CODEC_ID_NONE) {
      const auto config = track.format->private_data();
      const size_t index = codec == media::CodecId::AVE_CODEC_ID_HEVC ? 21 : 4;
      if (config && config->size() > index && config->data()[0] == 1) {
        length_size = (config->data()[index] & 3) + 1U;
      }
    }
    for (auto& frame : track.frames) {
      auto* meta = frame->meta();
      meta->SetDts(base::Timestamp::Micros(meta->dts().us() + offset));
      meta->SetPts(base::Timestamp::Micros(meta->pts().us() + offset));
      if (length_size > 0) {
        if (auto caption = ReadCaptionPacket(*frame, codec, length_size)) {
          captions.push_back(std::move(caption));
        }
      }
      if (packets) {
        packets->QueueAccessunit(std::move(frame));
      }
    }
  }
  QueueCaptionsLocked(std::move(captions));
  return OK;
}

status_t HttpLiveSource::LoadTsSegmentLocked(
    const std::shared_ptr<DataSource>& data_source,
    int64_t segment_start_time_us,
    bool update_subtitle_anchor,
    bool captions_only) {
  TsSegmentExtractor extractor(data_source);
  status_t err = extractor.Parse();
  if (err != OK) {
    return err;
  }

  if (captions_only) {
    auto source = extractor.GetSource(MediaType::VIDEO);
    if (!source || !source->GetFormat()) {
      return OK;
    }
    const auto codec = CaptionVideoCodec(*source->GetFormat());
    std::vector<std::shared_ptr<media::MediaFrame>> captions;
    std::shared_ptr<media::MediaFrame> frame;
    while (source->DequeueAccessUnit(frame) == OK && frame) {
      auto pts = frame->meta()->pts();
      if (pts.IsFinite()) {
        frame->meta()->SetPts(
            base::Timestamp::Micros(pts.us() + segment_start_time_us));
        if (auto caption = ReadCaptionPacket(*frame, codec, 0)) {
          captions.push_back(std::move(caption));
        }
      }
    }
    QueueCaptionsLocked(std::move(captions));
    return OK;
  }

  if (update_subtitle_anchor) {
    if (const auto pts = extractor.FirstPtsUs()) {
      subtitle_anchors_[segment_start_time_us] = {
          .transport_us = *pts,
          .media_us = segment_start_time_us,
          .is_mpeg_ts = true,
      };
    }
  }

  for (MediaType media_type : {MediaType::AUDIO, MediaType::VIDEO}) {
    auto source = extractor.GetSource(media_type);
    if (!source) {
      continue;
    }

    std::shared_ptr<media::MediaMeta> format = source->GetFormat();
    if (!format) {
      continue;
    }

    err = EnsureTrackStateLocked(media_type, format);
    if (err != OK) {
      return err;
    }

    err = QueueTsPacketsLocked(media_type, source, segment_start_time_us);
    if (err != OK) {
      return err;
    }
  }

  return OK;
}

status_t HttpLiveSource::FetchUrlLocked(const std::string& url,
                                        std::vector<uint8_t>& data) {
  return FetchUrlRangeLocked(url, 0, -1, data);
}

status_t HttpLiveSource::FetchUrlRangeLocked(const std::string& url,
                                             off64_t offset,
                                             int64_t length,
                                             std::vector<uint8_t>& data) {
  return FetchBytes(http_provider_, headers_, url, offset, length, data,
                    std::numeric_limits<size_t>::max());
}

status_t HttpLiveSource::FetchTextLocked(const std::string& url,
                                         std::string& text) {
  std::vector<uint8_t> bytes;
  status_t err = FetchUrlLocked(url, bytes);
  if (err != OK) {
    return err;
  }
  text.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  return OK;
}

void HttpLiveSource::QueueCaptionsLocked(
    std::vector<std::shared_ptr<media::MediaFrame>> captions) {
  if (captions.empty()) {
    return;
  }
  std::ranges::stable_sort(
      captions, {}, [](const auto& packet) { return packet->meta()->pts(); });
  const auto queue =
      selected_subtitle_ && subtitle_tracks_[*selected_subtitle_].uri.empty()
          ? std::atomic_load(&subtitle_packet_source_)
          : nullptr;
  const auto previous_count = subtitle_tracks_.size();
  for (auto& packet : captions) {
    if (discover_caption_tracks_) {
      if (!packet->size()) {
        caption_probe_.ResetPacket();
      }
      for (const auto& service :
           caption_probe_.Parse({packet->data(), packet->size()})) {
        const auto codec = service.digital
                               ? media::CodecId::AVE_CODEC_ID_EIA_708
                               : media::CodecId::AVE_CODEC_ID_EIA_608;
        auto format = media::MediaMeta::CreatePtr(
            MediaType::SUBTITLE, media::MediaMeta::FormatType::kTrack);
        format
            ->SetMime(service.digital ? media::MEDIA_MIMETYPE_TEXT_CEA_708
                                      : media::MEDIA_MIMETYPE_TEXT_CEA_608)
            .SetCodec(codec);
        auto& description = format->track_info()->description;
        description.id = service.number;
        description.title = (service.digital ? "SERVICE" : "CC") +
                            std::to_string(service.number);
        subtitle_tracks_.push_back(
            {.index = tracks_.size() + subtitle_tracks_.size(),
             .format = std::move(format)});
        has_caption_tracks_ = true;
      }
    }
    if (queue) {
      queue->QueueAccessunit(packet);
    }
    caption_history_.push_back(std::move(packet));
  }
  constexpr size_t kMaxCaptionPackets = 4096;
  constexpr int64_t kCaptionHistoryUs = 30'000'000;
  const auto cutoff =
      caption_history_.back()->meta()->pts().us() - kCaptionHistoryUs;
  while (caption_history_.size() > kMaxCaptionPackets ||
         caption_history_.front()->meta()->pts().us() < cutoff) {
    caption_history_.pop_front();
  }
  if (auto callback = notify()) {
    if (prepared_ && previous_count != subtitle_tracks_.size()) {
      callback->OnSubtitleTracksChanged();
    }
    if (queue) {
      callback->OnFetchData(MediaType::SUBTITLE);
    }
  }
}

status_t HttpLiveSource::QueueTsPacketsLocked(
    MediaType media_type,
    const std::shared_ptr<media::mpeg2ts::PacketSource>& source,
    int64_t segment_start_time_us) {
  TrackState* track = FindTrackLocked(media_type);
  if (!track || !track->packet_source) {
    return UNKNOWN_ERROR;
  }

  const auto codec = (has_caption_tracks_ || discover_caption_tracks_) &&
                             media_type == MediaType::VIDEO
                         ? CaptionVideoCodec(*track->format)
                         : media::CodecId::AVE_CODEC_ID_NONE;
  std::vector<std::shared_ptr<media::MediaFrame>> captions;
  size_t packet_count = 0;
  for (;;) {
    std::shared_ptr<media::MediaFrame> packet;
    status_t err = source->DequeueAccessUnit(packet);
    if (err == media::INFO_DISCONTINUITY) {
      continue;
    }
    if (err == media::ERROR_END_OF_STREAM) {
      AVE_LOG(LS_VERBOSE) << "HttpLiveSource queued " << packet_count
                          << " packets for "
                          << (media_type == MediaType::AUDIO ? "audio"
                                                             : "video")
                          << " at segment_start_us=" << segment_start_time_us;
      QueueCaptionsLocked(std::move(captions));
      return OK;
    }
    if (err != OK) {
      return err;
    }

    if (!packet) {
      continue;
    }

    NormalizeTsFrameTimestampLocked(track, packet, segment_start_time_us);
    if (codec != media::CodecId::AVE_CODEC_ID_NONE) {
      if (auto caption = ReadCaptionPacket(*packet, codec, 0)) {
        captions.push_back(std::move(caption));
      }
    }
    track->packet_source->QueueAccessunit(packet);
    ++packet_count;
  }
}

void HttpLiveSource::NormalizeTsFrameTimestampLocked(
    TrackState* track,
    const std::shared_ptr<media::MediaFrame>& frame,
    int64_t segment_start_time_us) {
  if (!track || !frame) {
    return;
  }

  const int64_t input_timestamp_us = frame->meta()->pts().us_or(-1);
  int64_t timestamp_us = input_timestamp_us;
  // Android's MediaCodec uses zero for an absent timestamp. Some TS PES
  // packets contain no PTS, and the parser consequently leaves an access
  // unit at its default zero value. Only the first frame of a segment may
  // legitimately be zero; subsequent zeros need interpolation.
  const bool has_stale_zero_timestamp =
      timestamp_us == 0 && track->next_timestamp_us > segment_start_time_us;
  if (track->timestamp_segment_start_us != segment_start_time_us) {
    track->timestamp_segment_start_us = segment_start_time_us;
    // Each TS segment has its own relative PES time base. Video often starts
    // at the first IDR (for example +2 s into the segment) while audio starts
    // near zero. Align every track's first AU with its own preceding AU rather
    // than creating an artificial gap from that relative offset.
    if (input_timestamp_us >= 0 && track->next_timestamp_us >= 0) {
      track->timestamp_offset_us =
          track->next_timestamp_us - input_timestamp_us;
    } else {
      track->timestamp_offset_us = segment_start_time_us;
    }
  }

  if (timestamp_us >= 0 && !has_stale_zero_timestamp) {
    timestamp_us += track->timestamp_offset_us;
  } else if (track->next_timestamp_us >= 0) {
    timestamp_us = track->next_timestamp_us;
  } else {
    timestamp_us = segment_start_time_us;
  }

  frame->meta()->SetPts(base::Timestamp::Micros(timestamp_us));
  if (!frame->meta()->dts().IsFinite()) {
    frame->meta()->SetDts(base::Timestamp::Micros(timestamp_us));
  }

  int64_t frame_duration_us = kDefaultVideoFrameDurationUs;
  if (track->media_type == MediaType::AUDIO && track->format &&
      track->format->sample_rate() > 0) {
    frame_duration_us = 1024LL * 1000000LL / track->format->sample_rate();
  }
  track->next_timestamp_us = timestamp_us + frame_duration_us;
  AVE_LOG_IF(LS_INFO, base::AveConfig::GetInstance().demuxer_logs_enabled())
      << "HLS TS AU: type=" << static_cast<int32_t>(track->media_type)
      << " input_pts_us=" << input_timestamp_us
      << " normalized_pts_us=" << timestamp_us
      << " next_pts_us=" << track->next_timestamp_us
      << " size=" << frame->size();
}

status_t HttpLiveSource::EnsureTrackStateLocked(
    MediaType media_type,
    const std::shared_ptr<media::MediaMeta>& format) {
  TrackState* track = FindTrackLocked(media_type);
  if (!track) {
    TrackState state;
    state.index = tracks_.size() + (prepared_ ? subtitle_tracks_.size() : 0);
    state.media_type = media_type;
    state.format = CloneMeta(format);
    if (state.format) {
      state.format->SetDuration(base::TimeDelta::Micros(duration_us_));
    }
    state.packet_source = std::make_shared<PacketSource>(state.format);
    tracks_.push_back(std::move(state));
    PublishTrackPacketSourceLocked(media_type, tracks_.back().packet_source);
    return OK;
  }

  if (format) {
    track->format = CloneMeta(format);
  }
  if (track->format) {
    track->format->SetDuration(base::TimeDelta::Micros(duration_us_));
  }
  if (track->packet_source) {
    track->packet_source->SetFormat(track->format);
    PublishTrackPacketSourceLocked(media_type, track->packet_source);
  }
  return OK;
}

void HttpLiveSource::PublishTrackPacketSourceLocked(
    MediaType media_type,
    std::shared_ptr<PacketSource> source) {
  if (media_type == MediaType::AUDIO) {
    std::atomic_store_explicit(&audio_packet_source_, std::move(source),
                               std::memory_order_release);
  } else if (media_type == MediaType::VIDEO) {
    std::atomic_store_explicit(&video_packet_source_, std::move(source),
                               std::memory_order_release);
  }
}

HttpLiveSource::TrackState* HttpLiveSource::FindTrackLocked(
    MediaType media_type) {
  for (auto& track : tracks_) {
    if (track.media_type == media_type) {
      return &track;
    }
  }
  return nullptr;
}

const HttpLiveSource::TrackState* HttpLiveSource::FindTrackLocked(
    MediaType media_type) const {
  for (const auto& track : tracks_) {
    if (track.media_type == media_type) {
      return &track;
    }
  }
  return nullptr;
}

bool HttpLiveSource::HasSufficientBufferedDataLocked() const {
  if (tracks_.empty()) {
    return false;
  }

  for (const auto& track : tracks_) {
    if (!track.packet_source) {
      return false;
    }

    status_t result = OK;
    const size_t access_unit_count =
        track.packet_source->GetAvailableBufferCount(&result);
    if (result != OK) {
      return false;
    }

    int64_t access_unit_duration_us = kDefaultVideoFrameDurationUs;
    if (track.media_type == MediaType::AUDIO && track.format &&
        track.format->sample_rate() > 0) {
      access_unit_duration_us =
          1024LL * 1000000LL / track.format->sample_rate();
    }
    if (std::cmp_less(access_unit_count,
                      kMinBufferedDurationUs / access_unit_duration_us)) {
      return false;
    }
  }
  return true;
}

status_t HttpLiveSource::FinishPrepareLocked() {
  if (tracks_.empty()) {
    return UNKNOWN_ERROR;
  }
  const auto* video = FindTrackLocked(MediaType::VIDEO);
  if (has_caption_tracks_ &&
      (!video || CaptionVideoCodec(*video->format) ==
                     media::CodecId::AVE_CODEC_ID_NONE)) {
    std::erase_if(subtitle_tracks_,
                  [](const auto& track) { return track.uri.empty(); });
    has_caption_tracks_ = false;
  }
  for (size_t i = 0; i < subtitle_tracks_.size(); ++i) {
    subtitle_tracks_[i].index = tracks_.size() + i;
  }
  prepared_ = true;
  return OK;
}

void HttpLiveSource::ResetLocked() {
  master_url_.clear();
  headers_.clear();
  playlist_ = http_live::Playlist();
  source_format_.reset();
  tracks_.clear();
  selected_subtitle_.reset();
  subtitle_tracks_.clear();
  caption_history_.clear();
  has_caption_tracks_ = false;
  discover_caption_tracks_ = true;
  caption_probe_ = {};
  caption_preroll_pending_ = false;
  subtitle_anchors_.clear();
  program_date_origin_us_.reset();
  ResetSubtitleQueueLocked(0);
  primary_stream_ = StreamState();
  audio_stream_ = StreamState();
  duration_us_ = -1;
  prepared_ = false;
  started_ = false;
  end_of_stream_ = false;
  std::atomic_store_explicit(&audio_packet_source_,
                             std::shared_ptr<PacketSource>(),
                             std::memory_order_release);
  std::atomic_store_explicit(&video_packet_source_,
                             std::shared_ptr<PacketSource>(),
                             std::memory_order_release);
  dequeue_ready_.store(false, std::memory_order_release);
  dequeue_eos_.store(false, std::memory_order_release);
  segment_load_in_progress_.store(false, std::memory_order_release);
}

}  // namespace player
}  // namespace ave
