#include "avp_subtitle_decoder.h"

#include "media/subtitle/xsub.h"

#include <strings.h>
#include <algorithm>
#include <cmath>
#include <tuple>

#include "base/data_source/file_source.h"
#include "base/data_source/http_source.h"
#include "media/foundation/media_errors.h"

namespace ave::player {
using media::MediaMeta;
using media::Message;
using State = PlayerState;
namespace {
// Exact tags outrank a shared primary language. Unknown tags carry no
// language preference.
int LanguageMatch(std::string_view lhs, std::string_view rhs) {
  const auto equal = [](std::string_view a, std::string_view b) {
    return a.size() == b.size() && !a.empty() &&
           strncasecmp(a.data(), b.data(), a.size()) == 0;
  };
  const auto lhs_primary = lhs.substr(0, lhs.find_first_of("-_"));
  const auto rhs_primary = rhs.substr(0, rhs.find_first_of("-_"));
  if (equal(lhs_primary, "und") || equal(lhs_primary, "zxx") ||
      !equal(lhs_primary, rhs_primary)) {
    return 0;
  }
  return equal(lhs, rhs) ? 2 : 1;
}

std::shared_ptr<DataSource> OpenSubtitleData(
    const std::string& name,
    const std::shared_ptr<base::net::HTTPProvider>& http) {
  std::string_view path(name);
  if (path.starts_with("file://")) {
    path.remove_prefix(7);
  }
  if (path.find("://") == path.npos) {
    return std::make_shared<base::FileSource>(path.data());
  }
  if (!http || (strncasecmp(name.c_str(), "http://", 7) != 0 &&
                strncasecmp(name.c_str(), "https://", 8) != 0)) {
    return {};
  }
  auto connection = http->CreateConnection();
  return connection ? std::make_shared<base::HTTPSource>(
                          std::move(connection), name,
                          std::unordered_map<std::string, std::string>{})
                    : nullptr;
}

std::string ReadSubtitleData(const std::shared_ptr<DataSource>& source,
                             const std::atomic<bool>& cancelled,
                             off64_t limit) {
  off64_t size = 0;
  if (!source || source->GetSize(&size) != OK || size <= 0 || size > limit) {
    return {};
  }
  std::string bytes(static_cast<size_t>(size), '\0');
  for (size_t at = 0; at < bytes.size();) {
    if (cancelled) {
      return {};
    }
    const auto n = source->ReadAt(static_cast<off64_t>(at), bytes.data() + at,
                                  std::min<size_t>(65536, bytes.size() - at));
    if (n <= 0 || static_cast<size_t>(n) > bytes.size() - at) {
      return {};
    }
    at += static_cast<size_t>(n);
  }
  return bytes;
}

void LoadSubtitle(const std::shared_ptr<Message>& result,
                  const std::atomic<bool>& cancelled,
                  const std::string& name,
                  std::shared_ptr<DataSource> source,
                  std::shared_ptr<DataSource> companion,
                  const std::shared_ptr<base::net::HTTPProvider>& http) {
  if (cancelled) {
    return;
  }
  constexpr off64_t kMaxBytes = 64 * 1024 * 1024;
  result->setInt32("error", media::ERROR_IO);
  const size_t path_length = name.find_first_of("?#");
  const auto path = std::string_view(name).substr(0, path_length);
  const auto extension =
      path.size() >= 4 ? path.substr(path.size() - 4) : std::string_view();
  const bool idx =
      extension.size() == 4 && strncasecmp(extension.data(), ".idx", 4) == 0;
  const bool sub =
      extension.size() == 4 && strncasecmp(extension.data(), ".sub", 4) == 0;
  if (!source) {
    source = OpenSubtitleData(name, http);
    if (!companion && (idx || sub)) {
      std::string pair_name = name;
      pair_name.replace(path.size() - 4, 4, idx ? ".sub" : ".idx");
      companion = OpenSubtitleData(pair_name, http);
      if (sub) {
        std::swap(source, companion);
      }
    }
  }
  if (companion || idx || sub) {
    const auto index = ReadSubtitleData(source, cancelled, 2 * 1024 * 1024);
    if (index.empty()) {
      return;
    }
    const auto sectors = ReadSubtitleData(
        companion, cancelled, kMaxBytes - static_cast<off64_t>(index.size()));
    if (sectors.empty()) {
      return;
    }
    result->setInt32("error", media::ERROR_MALFORMED);
    result->setInt64("bytes",
                     static_cast<int64_t>(index.size() + sectors.size()));
    result->setObject(
        "vobsub", media::VobSub::OpenPair(
                      index, {reinterpret_cast<const uint8_t*>(sectors.data()),
                              sectors.size()}));
    return;
  }
  auto bytes = ReadSubtitleData(source, cancelled, kMaxBytes);
  if (bytes.empty()) {
    return;
  }
  result->setInt64("bytes", static_cast<int64_t>(bytes.size()));
  result->setInt32("error", media::ERROR_MALFORMED);
  if (bytes.starts_with("PG")) {
    result->setObject("pgs", media::PgsSource::Open(std::move(bytes)));
    return;
  }
  std::string_view text(bytes);
  if (text.starts_with("\xef\xbb\xbf")) {
    text.remove_prefix(3);
  }
  if (text.starts_with("[Script Info]") ||
      (text.find("[Events]") != text.npos &&
       (text.find("[V4 Styles]") != text.npos ||
        text.find("[V4+ Styles]") != text.npos))) {
    const auto codec = text.find("[V4 Styles]") != text.npos
                           ? media::CodecId::AVE_CODEC_ID_SSA
                           : media::CodecId::AVE_CODEC_ID_ASS;
    result->setInt32("codec", static_cast<int32_t>(codec));
    result->setObject("ass", media::AssSubtitle::Open(std::move(bytes)));
  } else if (text.starts_with("WEBVTT")) {
    result->setInt32("codec",
                     static_cast<int32_t>(media::CodecId::AVE_CODEC_ID_WEBVTT));
    result->setObject("timeline", media::ParseWebVtt(text));
  } else if (const auto first = text.find_first_not_of(" \t\r\n");
             first != text.npos && text[first] == '<') {
    auto timeline = std::make_shared<media::SubtitleTimeline>();
    if (media::AddTtml(*timeline, text)) {
      result->setInt32("codec",
                       static_cast<int32_t>(media::CodecId::AVE_CODEC_ID_TTML));
      result->setObject("timeline", std::move(timeline));
    }
  } else {
    result->setObject("timeline", media::ParseSubRip(bytes));
  }
}
}  // namespace

int32_t AVPSubtitleDecoder::AddSubtitleSource(
    std::string name,
    std::shared_ptr<DataSource> data,
    std::shared_ptr<DataSource> companion) {
  if (name.empty()) {
    return BAD_VALUE;
  }
  const auto id = next_subtitle_id_.fetch_add(1);
  if (id < kExternalTrackBase) {
    return BAD_VALUE;
  }
  auto msg = std::make_shared<Message>();
  msg->setWhat(kSubtitleAdd);
  msg->setString("name", name);
  msg->setObject("data", std::move(data));
  msg->setObject("companion", std::move(companion));
  msg->setInt32("id", id);
  auto status = submit_(msg);
  return status == OK ? id : status;
}
status_t AVPSubtitleDecoder::RemoveSubtitleSource(int32_t id) {
  if (id < kExternalTrackBase) {
    return BAD_VALUE;
  }
  auto msg = std::make_shared<Message>();
  msg->setWhat(kSubtitleRemove);
  msg->setInt32("id", id);
  return submit_(msg);
}
status_t AVPSubtitleDecoder::SetSubtitleOutput(
    std::shared_ptr<SubtitleOutput> output) {
  auto msg = std::make_shared<Message>();
  msg->setWhat(kSubtitleOutput);
  msg->setObject("output", std::move(output));
  return submit_(msg);
}
status_t AVPSubtitleDecoder::SetSubtitleViewport(SubtitleViewport viewport) {
  if (viewport.width <= 0 || viewport.height <= 0 ||
      !std::isfinite(viewport.left) || !std::isfinite(viewport.right) ||
      !std::isfinite(viewport.top) || !std::isfinite(viewport.bottom) ||
      viewport.right <= viewport.left || viewport.bottom <= viewport.top) {
    return BAD_VALUE;
  }
  auto msg = std::make_shared<Message>();
  msg->setWhat(kSubtitleViewport);
  msg->setObject("viewport", viewport);
  return submit_(msg);
}
status_t AVPSubtitleDecoder::SetSubtitleDelay(int64_t delay_us) {
  // Keep subtraction and conversion to a looper deadline within range.
  if (delay_us < -86400000000LL || delay_us > 86400000000LL) {
    return BAD_VALUE;
  }
  auto msg = std::make_shared<Message>();
  msg->setWhat(kSubtitleDelay);
  msg->setInt64("delay", delay_us);
  return submit_(msg);
}

void AVPSubtitleDecoder::ReadEmbeddedSubtitles() {
  const auto play = playback_();
  if (!play.source || play.seeking || selected_subtitle_ < 0 ||
      selected_subtitle_ >= kExternalTrackBase) {
    return;
  }
  auto& track = subtitle_tracks_[selected_subtitle_];
  if (!track.Ready()) {
    track.timeline = std::make_shared<media::SubtitleTimeline>();
  }
  const auto boxed_webvtt = [&] {
    const auto format = play.source->GetTrackInfo(MediaType::SUBTITLE);
    return format && format->track_info() &&
           format->track_info()->description.codec_tag == "wvtt";
  };
  std::shared_ptr<media::MediaFrame> frame;
  bool changed = false;
  while (play.source->DequeueAccessUnit(MediaType::SUBTITLE, frame) == OK &&
         frame) {
    auto start = frame->meta()->pts().us_or(-1);
    auto duration = frame->meta()->duration().us_or(0);
    if (track.cea && start >= 0) {
      changed |= track.cea->AddPacket(
          start, frame->size() ? std::span(frame->data(), frame->size())
                               : std::span<uint8_t>());

    } else if (track.dvb && frame->data() && start >= 0) {
      changed |= track.dvb->AddPacket(start, {frame->data(), frame->size()});
    } else if (track.teletext && frame->data() && start >= 0) {
      changed |=
          track.teletext->AddPacket(start, {frame->data(), frame->size()});
    } else if (track.pgs && frame->data()) {
      changed |= track.pgs->AddPacket(start, {frame->data(), frame->size()});
    } else if (track.vobsub && frame->data()) {
      changed |= track.vobsub->AddPacket({frame->data(), frame->size()}, start,
                                         duration);
    } else if (track.ass && frame->data()) {
      changed |= track.ass->AddPacket(
          {reinterpret_cast<const char*>(frame->data()), frame->size()}, start,
          duration);
    } else if (track.timeline && frame->data() &&
               frame->meta()->codec() == media::CodecId::AVE_CODEC_ID_XSUB) {
      const auto video = play.source->GetTrackInfo(MediaType::VIDEO);
      const auto format = play.source->GetTrackInfo(MediaType::SUBTITLE);
      if (video && format && format->track_info()) {
        changed |= media::AddXsub(
            *track.timeline, {frame->data(), frame->size()},
            format->track_info()->description.codec_tag == "DXSA",
            video->width(), video->height());
      }
    } else if (track.timeline && start >= 0 && duration > 0 &&
               start <= INT64_MAX - duration && frame->size() &&
               frame->data()) {
      const std::string_view payload(
          reinterpret_cast<const char*>(frame->data()), frame->size());
      const auto document_offset =
          frame->meta()->sample_info()->other().subtitle_time_offset_us;
      switch (frame->meta()->codec()) {
        case media::CodecId::AVE_CODEC_ID_TTML:
          changed |=
              media::AddTtml(*track.timeline, payload, start, start + duration,
                             document_offset.value_or(0));
          break;
        case media::CodecId::AVE_CODEC_ID_MOV_TEXT:
          changed |=
              media::AddTx3g(*track.timeline, payload, start, start + duration);
          break;
        case media::CodecId::AVE_CODEC_ID_WEBVTT:
          if (document_offset) {
            changed |=
                media::AddWebVtt(*track.timeline, payload, *document_offset);
          } else if (boxed_webvtt()) {
            for (const auto& cue : media::Mp4WebVttCues(payload)) {
              changed |=
                  media::AddSubtitleMarkup(*track.timeline, cue.payload, start,
                                           start + duration, cue.layout, true);
            }
          } else {
            changed |= media::AddSubtitleMarkup(*track.timeline, payload, start,
                                                start + duration, {}, true);
          }
          break;
        default:
          changed |= media::AddSubtitleMarkup(*track.timeline, payload, start,
                                              start + duration, {}, false);
          break;
      }
    }
  }
  if (changed) {
    UpdateSubtitles();
  }
}
void AVPSubtitleDecoder::OnSeek() {
  for (auto& [id, track] : subtitle_tracks_) {
    if (track.cea) {
      track.cea->Reset();
    }
    if (id < kExternalTrackBase && track.pgs) {
      *track.cancelled = true;
      track.cancelled = std::make_shared<std::atomic<bool>>(false);
      track.pgs = std::make_shared<media::PgsSource>();
    }
  }
  pending_subtitle_ = -1;
  bitmap_request_ = bitmap_cached_ = {-1, -1};
  bitmap_cues_.clear();
  ++subtitle_generation_;
  OnClockChanged(true);
}

void AVPSubtitleDecoder::ClearSubtitles() {
  const auto play = playback_();
  selected_subtitle_ = -1;
  std::erase_if(subtitle_tracks_, [&](const auto& item) {
    const auto& [id, track] = item;
    if (play.state == State::kStopping && id >= kExternalTrackBase &&
        track.Ready()) {
      return false;
    }
    if (track.cancelled) {
      *track.cancelled = true;
    }
    return true;
  });
  pending_subtitle_ = -1;
  bitmap_request_ = bitmap_cached_ = {-1, -1};
  bitmap_cues_.clear();
  ++subtitle_generation_;
  UpdateSubtitles(true);
}

void AVPSubtitleDecoder::SelectSubtitle(int32_t id) {
  const auto play = playback_();
  pending_subtitle_ = -1;
  bitmap_request_ = {-1, -1};
  auto it = subtitle_tracks_.find(id);
  if (id >= kExternalTrackBase && it != subtitle_tracks_.end() &&
      it->second.pgs && subtitle_output_) {
    int64_t display =
        it->second.pgs->DisplayAt(play.position_us - subtitle_delay_us_);
    if (display >= 0 && bitmap_cached_ != std::pair{id, display}) {
      pending_subtitle_ = id;
      ResolveBitmap(id, display);
      return;
    }
  }
  if ((id < 0 || id >= kExternalTrackBase) && selected_subtitle_ >= 0 &&
      selected_subtitle_ < kExternalTrackBase) {
    play.source->SelectTrack(selected_subtitle_, false);
  }
  selected_subtitle_ = id;
  ++subtitle_generation_;
  UpdateSubtitles(true);
}
void AVPSubtitleDecoder::EnsureWorker() {
  if (!subtitle_worker_) {
    subtitle_worker_ =
        std::make_unique<base::TaskRunner>(workers_.CreateTaskRunner(
            "AvpSubtitle", base::TaskRunnerFactory::Priority::NORMAL));
  }
}
void AVPSubtitleDecoder::ResolveBitmap(int32_t id, int64_t display) {
  if (bitmap_request_ == std::pair{id, display}) {
    return;
  }
  bitmap_request_ = {id, display};
  auto& track = subtitle_tracks_.at(id);
  auto msg = std::make_shared<Message>(kSubtitleBitmap, playback_().target);
  msg->setInt32("id", id);
  msg->setInt64("display", display);
  msg->setObject("cancelled", track.cancelled);
  EnsureWorker();
  subtitle_worker_->PostTask(
      [pgs = track.pgs, cancelled = track.cancelled, display, msg] {
        if (*cancelled) {
          return;
        }
        auto cues = pgs->Decode(display);
        if (cues) {
          msg->setObject("cues", std::move(*cues));
        }
        msg->post();
      });
}

void AVPSubtitleDecoder::UpdateSubtitles(bool force) {
  const auto play = playback_();
  ++subtitle_task_;
  if (!subtitle_output_) {
    return;
  }
  media::SubtitleSnapshot snapshot;
  const auto position = std::max<int64_t>(0, play.position_us);
  const int64_t time = position - subtitle_delay_us_;
  const auto track = subtitle_tracks_.find(selected_subtitle_);
  if (track != subtitle_tracks_.end() && !play.seeking &&
      play.state != State::kPlaybackCompleted && !play.clearing) {
    if (track->second.cea) {
      snapshot = track->second.cea->At(time);
    } else if (track->second.dvb) {
      snapshot = track->second.dvb->At(time);
    } else if (track->second.teletext) {
      snapshot = track->second.teletext->At(time);
    }
  }
  if (track != subtitle_tracks_.end() && track->second.timeline &&
      !play.seeking && play.state != State::kPlaybackCompleted &&
      !play.clearing) {
    snapshot = track->second.timeline->At(time);
  }
  if (track != subtitle_tracks_.end() && track->second.vobsub &&
      !play.seeking && play.state != State::kPlaybackCompleted &&
      !play.clearing) {
    snapshot = track->second.vobsub->At(time);
  }
  if (track != subtitle_tracks_.end() && track->second.ass && !play.seeking &&
      play.state != State::kPlaybackCompleted && !play.clearing) {
    const double width =
        static_cast<double>(subtitle_viewport_.right) - subtitle_viewport_.left;
    const double height =
        static_cast<double>(subtitle_viewport_.bottom) - subtitle_viewport_.top;
    const double scale = std::min(
        {1.0, 1920.0 / std::max(width, 1.0), 1080.0 / std::max(height, 1.0)});
    snapshot = track->second.ass->At(
        time, width >= 1 ? std::max(1, static_cast<int>(width * scale)) : 640,
        height >= 1 ? std::max(1, static_cast<int>(height * scale)) : 360);
  }
  if (track != subtitle_tracks_.end() && track->second.pgs && !play.seeking &&
      play.state != State::kPlaybackCompleted && !play.clearing) {
    int64_t display = track->second.pgs->DisplayAt(time);
    snapshot.next_us = track->second.pgs->Next(display);
    if (bitmap_cached_ == std::pair{selected_subtitle_, display}) {
      snapshot.cues = bitmap_cues_;
    } else if (display >= 0 && pending_subtitle_ < 0) {
      ResolveBitmap(selected_subtitle_, display);
    }
  }
  if (force || !last_cues_ || last_cues_->cues != snapshot.cues) {
    last_cues_ = std::make_shared<SubtitleCueGroup>(
        SubtitleCueGroup{.position_us = position,
                         .generation = subtitle_generation_,
                         .sequence = ++subtitle_sequence_,
                         .cues = std::move(snapshot.cues),
                         .viewport = subtitle_viewport_});
    subtitle_output_->OnCues(last_cues_);
  }
  if (snapshot.next_us && play.state == State::kPlaying && play.advancing) {
    const auto delay =
        std::clamp(static_cast<double>(*snapshot.next_us - time) / play.rate,
                   5000.0, 2000000.0);
    auto msg = std::make_shared<Message>(kSubtitleTick, play.target);
    msg->setInt64("task", subtitle_task_);
    msg->post(static_cast<int64_t>(delay));
  }
}
void AVPSubtitleDecoder::HandleSubtitle(const std::shared_ptr<Message>& msg) {
  const auto play = playback_();
  int32_t id = -1;
  msg->findInt32("id", &id);
  auto listener = play.listener;
  switch (msg->what()) {
    case kSubtitleAdd: {
      if (!play.source || play.clearing || play.state == State::kStopped ||
          play.state == State::kError || subtitle_tracks_.size() >= 128) {
        if (listener) {
          listener->OnSubtitleError(id, INVALID_OPERATION);
        }
        return;
      }
      std::string name;
      msg->findString("name", name);
      std::shared_ptr<DataSource> data;
      msg->findObject("data", data);
      std::shared_ptr<DataSource> companion;
      msg->findObject("companion", companion);
      auto& track = subtitle_tracks_[id];
      track.meta = MediaMeta::CreatePtr(MediaType::SUBTITLE,
                                        MediaMeta::FormatType::kTrack);
      track.meta->SetMime("application/x-subrip")
          .SetCodec(media::CodecId::AVE_CODEC_ID_SUBRIP);
      track.meta->track_info()->description.title =
          name.substr(name.find_last_of('/') + 1);
      EnsureWorker();
      auto done = std::make_shared<Message>(kSubtitleLoaded, play.target);
      done->setInt32("id", id);
      track.cancelled = std::make_shared<std::atomic<bool>>(false);
      subtitle_worker_->PostTask(
          [http = http_provider_, cancelled = track.cancelled,
           name = std::move(name), data = std::move(data),
           companion = std::move(companion), done] {
            LoadSubtitle(done, *cancelled, name, data, companion, http);
            if (*cancelled) {
              return;
            }
            done->post();
          });
      break;
    }
    case kSubtitleLoaded: {
      auto it = subtitle_tracks_.find(id);
      if (it == subtitle_tracks_.end()) {
        return;
      }
      msg->findObject("timeline", it->second.timeline);
      int32_t codec = 0;
      msg->findInt32("codec", &codec);
      if (codec == static_cast<int32_t>(media::CodecId::AVE_CODEC_ID_TTML)) {
        it->second.meta->SetMime("application/ttml+xml")
            .SetCodec(media::CodecId::AVE_CODEC_ID_TTML);
      } else if (codec ==
                 static_cast<int32_t>(media::CodecId::AVE_CODEC_ID_WEBVTT)) {
        it->second.meta->SetMime("text/vtt")
            .SetCodec(media::CodecId::AVE_CODEC_ID_WEBVTT);
      }
      if (msg->findObject("vobsub", it->second.vobsub) && it->second.vobsub) {
        it->second.meta->SetMime("application/vobsub")
            .SetCodec(media::CodecId::AVE_CODEC_ID_DVD_SUBTITLE);
      }
      if (msg->findObject("ass", it->second.ass) && it->second.ass) {
        it->second.meta->SetMime("text/x-ass")
            .SetCodec(static_cast<media::CodecId>(codec));
      }
      if (msg->findObject("pgs", it->second.pgs) && it->second.pgs) {
        it->second.meta->SetMime("application/pgs")
            .SetCodec(media::CodecId::AVE_CODEC_ID_HDMV_PGS_SUBTITLE);
      }
      msg->findInt64("bytes", &it->second.file_size);
      int64_t total = 0;
      for (const auto& item : subtitle_tracks_) {
        total += item.second.file_size;
      }
      if (total > 96 * 1024 * 1024 || !it->second.Ready()) {
        subtitle_tracks_.erase(it);
        int32_t error = media::ERROR_MALFORMED;
        msg->findInt32("error", &error);
        if (listener) {
          listener->OnSubtitleError(id, error);
        }
      } else if (play.state != State::kPreparing &&
                 play.state != State::kIdle) {
        refresh_();
        if (listener) {
          listener->OnSubtitleTracksChanged();
        }
      }
      break;
    }
    case kSubtitleBitmap: {
      int64_t display = -1;
      msg->findInt64("display", &display);
      std::shared_ptr<std::atomic<bool>> cancelled;
      msg->findObject("cancelled", cancelled);
      if (!cancelled || *cancelled ||
          bitmap_request_ != std::pair{id, display} ||
          !subtitle_tracks_.contains(id)) {
        return;
      }
      bitmap_request_ = {-1, -1};
      media::SubtitleCues cues;
      if (!msg->findObject("cues", cues)) {
        if (pending_subtitle_ == id) {
          pending_subtitle_ = -1;
        } else if (selected_subtitle_ == id && id >= kExternalTrackBase) {
          SelectSubtitle(-1);
        }
        if (id < kExternalTrackBase) {
          bitmap_cached_ = {id, display};
          bitmap_cues_.clear();
          UpdateSubtitles();
        } else {
          refresh_();
          if (listener) {
            listener->OnSubtitleError(id, media::ERROR_MALFORMED);
          }
        }
        return;
      }
      bitmap_cached_ = {id, display};
      bitmap_cues_ = std::move(cues);
      if (pending_subtitle_ == id) {
        SelectSubtitle(id);
        if (pending_subtitle_ < 0) {
          refresh_();
          if (listener) {
            listener->OnSubtitleTracksChanged();
          }
        }
      } else {
        UpdateSubtitles();
      }
      break;
    }
    case kSubtitleRemove:
      if (auto it = subtitle_tracks_.find(id);
          it != subtitle_tracks_.end() && it->second.cancelled) {
        *it->second.cancelled = true;
      }
      if (!subtitle_tracks_.erase(id)) {
        return;
      }
      if (pending_subtitle_ == id) {
        pending_subtitle_ = -1;
      }
      if (bitmap_cached_.first == id) {
        bitmap_cached_ = {-1, -1};
        bitmap_cues_.clear();
      }
      if (selected_subtitle_ == id) {
        selected_subtitle_ = -1;
        ++subtitle_generation_;
        UpdateSubtitles(true);
      }
      if (play.state != State::kPreparing && play.state != State::kIdle) {
        refresh_();
      }
      if (listener) {
        listener->OnSubtitleTracksChanged();
      }
      break;
    case kSubtitleOutput:
      if (subtitle_output_) {
        auto empty = std::make_shared<SubtitleCueGroup>(
            SubtitleCueGroup{.position_us = 0,
                             .generation = ++subtitle_generation_,
                             .sequence = ++subtitle_sequence_,
                             .cues = {},
                             .viewport = subtitle_viewport_});
        subtitle_output_->OnCues(empty);
      }
      msg->findObject("output", subtitle_output_);
      last_cues_.reset();
      UpdateSubtitles(true);
      break;
    case kSubtitleViewport: {
      SubtitleViewport viewport;
      if (msg->findObject("viewport", viewport) &&
          subtitle_viewport_ != viewport) {
        subtitle_viewport_ = viewport;
        UpdateSubtitles(true);
      }
      break;
    }
    case kSubtitleDelay:
      msg->findInt64("delay", &subtitle_delay_us_);
      UpdateSubtitles(true);
      break;
    case kSubtitleTick: {
      int64_t token = 0;
      if (!msg->findInt64("task", &token) || token == subtitle_task_) {
        UpdateSubtitles();
      }
      break;
    }
  }
}
bool AVPSubtitleDecoder::HasExternalTracks() const {
  return std::ranges::any_of(subtitle_tracks_, [](const auto& item) {
    return item.first >= kExternalTrackBase && item.second.Ready();
  });
}
void AVPSubtitleDecoder::ForEachExternalTrack(
    const std::function<void(int32_t, const std::shared_ptr<MediaMeta>&)>&
        visit) const {
  for (const auto& [id, track] : subtitle_tracks_) {
    if (id >= kExternalTrackBase && track.Ready()) {
      visit(id, track.meta);
    }
  }
}
bool AVPSubtitleDecoder::SupportsEmbedded(media::CodecId codec) {
  switch (codec) {
    case media::CodecId::AVE_CODEC_ID_EIA_608:
    case media::CodecId::AVE_CODEC_ID_EIA_708:
    case media::CodecId::AVE_CODEC_ID_SUBRIP:
    case media::CodecId::AVE_CODEC_ID_WEBVTT:
    case media::CodecId::AVE_CODEC_ID_MOV_TEXT:
    case media::CodecId::AVE_CODEC_ID_TTML:
    case media::CodecId::AVE_CODEC_ID_ASS:
    case media::CodecId::AVE_CODEC_ID_SSA:
    case media::CodecId::AVE_CODEC_ID_DVB_SUBTITLE:
    case media::CodecId::AVE_CODEC_ID_DVB_TELETEXT:
    case media::CodecId::AVE_CODEC_ID_XSUB:
    case media::CodecId::AVE_CODEC_ID_DVD_SUBTITLE:
    case media::CodecId::AVE_CODEC_ID_HDMV_PGS_SUBTITLE:
      return true;
    default:
      return false;
  }
}

void AVPSubtitleDecoder::SelectDefaultTrack() {
  const auto source = playback_().source;
  const auto audio = source->GetTrackInfo(media::MediaType::AUDIO);
  const std::string_view audio_language =
      audio && audio->track_info() ? audio->track_info()->description.language
                                   : std::string_view();
  using Priority = std::tuple<int, size_t, int, bool, bool>;
  std::vector<std::pair<Priority, int32_t>> candidates;
  for (size_t i = 0, count = source->GetTrackCount(); i < count; ++i) {
    const auto track = source->GetTrackInfo(i);
    if (!track || track->stream_type() != media::MediaType::SUBTITLE ||
        !SupportsEmbedded(track->codec()) || !track->track_info()) {
      continue;
    }
    const auto& description = track->track_info()->description;
    const bool forced = (description.disposition & media::kTrackForced) != 0;
    const bool is_default =
        (description.disposition & media::kTrackDefault) != 0;
    Priority priority{
        forced && LanguageMatch(description.language, audio_language) ? 1
        : is_default                                                  ? 2
                                                                      : 3,
        0, 0, false, false};
    for (size_t preference = 0; preference < preferred_languages_.size();
         ++preference) {
      const int match =
          LanguageMatch(description.language, preferred_languages_[preference]);
      if (match != 0) {
        priority = {0, preference, -match, forced, !is_default};
        break;
      }
    }
    candidates.emplace_back(priority, static_cast<int32_t>(i));
  }
  std::ranges::sort(candidates);
  for (const auto& candidate : candidates) {
    if (SelectTrack(candidate.second, true, false) == OK) {
      return;
    }
  }
}

status_t AVPSubtitleDecoder::SelectTrack(int32_t id, bool select, bool notify) {
  const bool embedded = id < kExternalTrackBase;
  const auto play = playback_();
  if (!embedded) {
    const auto track = subtitle_tracks_.find(id);
    if (track == subtitle_tracks_.end() || !track->second.Ready()) {
      return BAD_VALUE;
    }
  }
  if (!select && selected_subtitle_ != id && pending_subtitle_ != id) {
    return OK;
  }
  if (embedded && select) {
    const auto meta = play.source->GetTrackInfo(static_cast<size_t>(id));
    std::shared_ptr<media::AssSubtitle> ass;
    if (meta &&
        (meta->codec() == media::CodecId::AVE_CODEC_ID_ASS ||
         meta->codec() == media::CodecId::AVE_CODEC_ID_SSA) &&
        !subtitle_tracks_[id].ass) {
      const auto data = meta->private_data();
      if (!data) {
        return media::ERROR_MALFORMED;
      }
      const auto& fonts = meta->track_info()->subtitle_fonts;
      ass = media::AssSubtitle::OpenEmbedded(
          {data->data(), data->size()},
          fonts ? std::span<const media::SubtitleFont>(*fonts)
                : std::span<const media::SubtitleFont>());
      if (!ass) {
        return media::ERROR_MALFORMED;
      }
    }
    std::shared_ptr<media::VobSub> vobsub;
    if (meta && meta->codec() == media::CodecId::AVE_CODEC_ID_DVD_SUBTITLE &&
        !subtitle_tracks_[id].vobsub) {
      const auto data = meta->private_data();
      vobsub = media::VobSub::Open(
          data ? std::string_view(data->data<char>(), data->size())
               : std::string_view());
      if (!vobsub) {
        return media::ERROR_MALFORMED;
      }
    }
    ReadEmbeddedSubtitles();
    auto result = play.source->SelectTrackAt(id, true, play.position_us);
    if (result != OK) {
      return result;
    }
    auto& track = subtitle_tracks_[id];
    if (meta && (meta->codec() == media::CodecId::AVE_CODEC_ID_EIA_608 ||
                 meta->codec() == media::CodecId::AVE_CODEC_ID_EIA_708)) {
      track.cea = std::make_shared<media::CeaCaption>(
          meta->codec() == media::CodecId::AVE_CODEC_ID_EIA_708,
          static_cast<int>(meta->track_info()->description.id.value_or(1)));
    }
    if (meta && meta->codec() == media::CodecId::AVE_CODEC_ID_DVB_SUBTITLE &&
        !track.dvb) {
      const auto data = meta->private_data();
      track.dvb = std::make_shared<media::DvbSubtitle>(
          data ? std::span<const uint8_t>(data->data(), data->size())
               : std::span<const uint8_t>());
    }
    if (meta && meta->codec() == media::CodecId::AVE_CODEC_ID_DVB_TELETEXT &&
        !track.teletext) {
      track.teletext =
          std::make_shared<media::TeletextSubtitle>(static_cast<unsigned>(
              meta->track_info()->description.id.value_or(888)));
    }
    if (ass) {
      track.ass = std::move(ass);
    }
    if (vobsub) {
      track.vobsub = std::move(vobsub);
    }
    if (meta &&
        meta->codec() == media::CodecId::AVE_CODEC_ID_HDMV_PGS_SUBTITLE &&
        !track.pgs) {
      track.pgs = std::make_shared<media::PgsSource>();
      track.cancelled = std::make_shared<std::atomic<bool>>(false);
    }
  }
  SelectSubtitle(select ? id : -1);
  if (select && embedded) {
    ReadEmbeddedSubtitles();
  }
  if (notify) {
    refresh_();
    if (pending_subtitle_ < 0 && play.listener) {
      play.listener->OnSubtitleTracksChanged();
    }
  }
  return OK;
}
}  // namespace ave::player
