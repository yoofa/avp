#include "avp_subtitle_decoder.h"

#include <strings.h>
#include <algorithm>
#include <cmath>

#include "base/data_source/file_source.h"
#include "base/data_source/http_source.h"
#include "media/foundation/media_errors.h"

namespace ave::player {
using media::MediaMeta;
using media::Message;
using State = PlayerState;
namespace {
void LoadSubtitle(const std::shared_ptr<Message>& result,
                  const std::atomic<bool>& cancelled,
                  const std::string& name,
                  std::shared_ptr<DataSource> source,
                  const std::shared_ptr<base::net::HTTPProvider>& http) {
  if (cancelled) {
    return;
  }
  result->setInt32("error", media::ERROR_IO);
  if (!source) {
    std::string_view path(name);
    if (path.starts_with("file://")) {
      path.remove_prefix(7);
    }
    if (path.find("://") != path.npos) {
      if (!http || (strncasecmp(name.c_str(), "http://", 7) != 0 &&
                    strncasecmp(name.c_str(), "https://", 8) != 0)) {
        return;
      }
      auto connection = http->CreateConnection();
      if (!connection) {
        return;
      }
      source = std::make_shared<base::HTTPSource>(
          std::move(connection), name,
          std::unordered_map<std::string, std::string>{});
    } else {
      source = std::make_shared<base::FileSource>(path.data());
    }
  }
  off64_t size = 0;
  if (source->GetSize(&size) != OK || size <= 0 || size > 64 * 1024 * 1024) {
    return;
  }
  result->setInt64("bytes", size);
  std::string bytes(static_cast<size_t>(size), '\0');
  for (size_t at = 0; at < bytes.size();) {
    if (cancelled) {
      return;
    }
    auto n = source->ReadAt(static_cast<off64_t>(at), bytes.data() + at,
                            std::min<size_t>(65536, bytes.size() - at));
    if (n <= 0 || static_cast<size_t>(n) > bytes.size() - at) {
      return;
    }
    at += static_cast<size_t>(n);
  }
  result->setInt32("error", media::ERROR_MALFORMED);
  if (bytes.starts_with("PG")) {
#if defined(AVE_SUBTITLE_PGS)
    result->setObject("pgs", media::PgsSource::Open(std::move(bytes)));
#else
    result->setInt32("error", media::ERROR_UNSUPPORTED);
#endif
    return;
  }
  result->setObject("timeline", media::ParseSubRip(bytes));
}
}  // namespace

int32_t AVPSubtitleDecoder::AddSubtitleSource(
    std::string name,
    std::shared_ptr<DataSource> data) {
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
  if (!play.source || selected_subtitle_ < 0 ||
      selected_subtitle_ >= kExternalTrackBase) {
    return;
  }
  auto& timeline = subtitle_tracks_[selected_subtitle_].timeline;
  if (!timeline) {
    timeline = std::make_shared<media::SubtitleTimeline>();
  }
  std::shared_ptr<media::MediaFrame> frame;
  bool changed = false;
  while (play.source->DequeueAccessUnit(MediaType::SUBTITLE, frame) == OK &&
         frame) {
    auto start = frame->meta()->pts().us_or(-1);
    auto duration = frame->meta()->duration().us_or(0);
    if (start >= 0 && duration > 0 && start <= INT64_MAX - duration &&
        frame->size() && frame->data()) {
      changed |= timeline->Add(
          start, start + duration,
          std::string_view(reinterpret_cast<const char*>(frame->data()),
                           frame->size()));
    }
  }
  if (changed) {
    UpdateSubtitles();
  }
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
#if defined(AVE_SUBTITLE_PGS)
  auto it = subtitle_tracks_.find(id);
  if (it != subtitle_tracks_.end() && it->second.pgs && subtitle_output_) {
    int display =
        it->second.pgs->DisplayAt(play.position_us - subtitle_delay_us_);
    if (display >= 0 && bitmap_cached_ != std::pair{id, display}) {
      pending_subtitle_ = id;
      ResolveBitmap(id, display);
      return;
    }
  }
#endif
  if ((id < 0 || id >= kExternalTrackBase) && selected_subtitle_ >= 0 &&
      selected_subtitle_ < kExternalTrackBase) {
    play.source->SelectTrack(selected_subtitle_, false);
  }
  selected_subtitle_ = id;
  ++subtitle_generation_;
  UpdateSubtitles(true);
}
void AVPSubtitleDecoder::ResolveBitmap(int32_t id, int display) {
#if defined(AVE_SUBTITLE_PGS)
  if (bitmap_request_ == std::pair{id, display}) {
    return;
  }
  bitmap_request_ = {id, display};
  auto& track = subtitle_tracks_.at(id);
  auto msg = std::make_shared<Message>(kSubtitleBitmap, playback_().target);
  msg->setInt32("id", id);
  msg->setInt32("display", display);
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
#endif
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
  if (track != subtitle_tracks_.end() && track->second.timeline &&
      !play.seeking && play.state != State::kPlaybackCompleted &&
      !play.clearing) {
    snapshot = track->second.timeline->At(time);
  }
#if defined(AVE_SUBTITLE_PGS)
  if (track != subtitle_tracks_.end() && track->second.pgs && !play.seeking &&
      play.state != State::kPlaybackCompleted && !play.clearing) {
    int display = track->second.pgs->DisplayAt(time);
    snapshot.next_us = track->second.pgs->Next(display);
    if (bitmap_cached_ == std::pair{selected_subtitle_, display}) {
      snapshot.cues = bitmap_cues_;
    } else if (display >= 0 && pending_subtitle_ < 0) {
      ResolveBitmap(selected_subtitle_, display);
    }
  }
#endif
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
      auto& track = subtitle_tracks_[id];
      track.meta = MediaMeta::CreatePtr(MediaType::SUBTITLE,
                                        MediaMeta::FormatType::kTrack);
      track.meta->SetMime("application/x-subrip")
          .SetCodec(media::CodecId::AVE_CODEC_ID_SUBRIP);
      track.meta->track_info()->description.title =
          name.substr(name.find_last_of('/') + 1);
      if (!subtitle_worker_) {
        subtitle_worker_ =
            std::make_unique<base::TaskRunner>(workers_.CreateTaskRunner(
                "AvpSubtitle", base::TaskRunnerFactory::Priority::NORMAL));
      }
      auto done = std::make_shared<Message>(kSubtitleLoaded, play.target);
      done->setInt32("id", id);
      track.cancelled = std::make_shared<std::atomic<bool>>(false);
      subtitle_worker_->PostTask(
          [http = http_provider_, cancelled = track.cancelled,
           name = std::move(name), data = std::move(data), done] {
            LoadSubtitle(done, *cancelled, name, data, http);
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
#if defined(AVE_SUBTITLE_PGS)
      int32_t display = -1;
      msg->findInt32("display", &display);
      if (bitmap_request_ != std::pair{id, display} ||
          !subtitle_tracks_.contains(id)) {
        return;
      }
      bitmap_request_ = {-1, -1};
      media::SubtitleCues cues;
      if (!msg->findObject("cues", cues)) {
        if (pending_subtitle_ == id) {
          pending_subtitle_ = -1;
        } else if (selected_subtitle_ == id) {
          SelectSubtitle(-1);
        }
        refresh_();
        if (listener) {
          listener->OnSubtitleError(id, media::ERROR_MALFORMED);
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
#endif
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
status_t AVPSubtitleDecoder::SelectTrack(int32_t id, bool select) {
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
    ReadEmbeddedSubtitles();
    auto result = play.source->SelectTrack(id, true);
    if (result != OK) {
      return result;
    }
  }
  SelectSubtitle(select ? id : -1);
  if (select && embedded) {
    ReadEmbeddedSubtitles();
  }
  refresh_();
  if (pending_subtitle_ < 0 && play.listener) {
    play.listener->OnSubtitleTracksChanged();
  }
  return OK;
}
}  // namespace ave::player
