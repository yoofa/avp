/*
 * avsync_controller.cc
 * Copyright (C) 2025 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */
#include <algorithm>
#include <cmath>

#include "base/ave_config.h"
#include "base/logging.h"
#include "base/time_utils.h"

#include "avsync_controller.h"

namespace ave {
namespace player {

AVSyncControllerImpl::AVSyncControllerImpl()
    : anchor_media_pts_us_(0),
      anchor_sys_time_us_(0),
      max_media_time_us_(-1),
      paused_(false),
      pause_sys_time_us_(0),
      pause_media_pts_us_(0),
      playback_rate_(1.0f),
      clock_type_(ClockType::kAudio) {}

AVSyncControllerImpl::~AVSyncControllerImpl() = default;

int64_t AVSyncControllerImpl::GetCurrentSystemTimeUs() const {
  return base::TimeMicros();
}

void AVSyncControllerImpl::UpdateAnchor(int64_t media_pts_us,
                                        int64_t sys_time_us,
                                        int64_t max_media_time_us) {
  std::scoped_lock lock(mutex_);

  if (max_media_time_us_ != -1 && !paused_) {
    const int64_t now_us = GetCurrentSystemTimeUs();
    int64_t current_delta = now_us - anchor_sys_time_us_;
    if (current_delta < 0) {
      current_delta = 0;
    }
    const int64_t current_clock =
        std::min(anchor_media_pts_us_ +
                     static_cast<int64_t>(static_cast<float>(current_delta) *
                                          playback_rate_),
                 max_media_time_us_);
    if (media_pts_us < current_clock) {
      // New anchor would move the clock backwards — skip anchor update.
      max_media_time_us_ =
          std::max({media_pts_us, max_media_time_us, max_media_time_us_});
      AVE_LOG_IF(base::LS_VERBOSE,
                 base::AveConfig::GetInstance().render_sync_logs_enabled())
          << "UpdateAnchor SKIPPED: media_pts_us=" << media_pts_us
          << " < current_clock=" << current_clock
          << " max_media=" << max_media_time_us_;
      return;
    }
  }

  anchor_media_pts_us_ = media_pts_us;
  anchor_sys_time_us_ = sys_time_us;
  max_media_time_us_ =
      std::max({media_pts_us, max_media_time_us, max_media_time_us_});

  AVE_LOG_IF(base::LS_VERBOSE,
             base::AveConfig::GetInstance().render_sync_logs_enabled())
      << "UpdateAnchor SET: anchor_media=" << anchor_media_pts_us_
      << " anchor_sys=" << anchor_sys_time_us_
      << " max_media=" << max_media_time_us_;

  if (paused_) {
    // If paused, update pause anchor as well
    pause_media_pts_us_ = media_pts_us;
    pause_sys_time_us_ = sys_time_us;
  }
}

void AVSyncControllerImpl::Reanchor(int64_t media_pts_us,
                                    int64_t sys_time_us,
                                    int64_t max_media_time_us) {
  std::scoped_lock lock(mutex_);
  const int64_t now_us = GetCurrentSystemTimeUs();
  const int64_t current_pts_us = GetMasterClockLocked(now_us);
  const int64_t reference_time_us = paused_ ? sys_time_us : now_us;
  const int64_t elapsed_us =
      std::max<int64_t>(0, reference_time_us - sys_time_us);
  const int64_t observed_pts_us =
      media_pts_us + static_cast<int64_t>(static_cast<double>(elapsed_us) *
                                          double{playback_rate_});

  anchor_media_pts_us_ = max_media_time_us_ == -1
                             ? observed_pts_us
                             : std::max(current_pts_us, observed_pts_us);
  anchor_sys_time_us_ = reference_time_us;
  if (playback_rate_ > 0.0f) {
    // The new clock line reaches the current position at this future time.
    // Keep returning the current position until then.
    const int64_t lag_us = anchor_media_pts_us_ - observed_pts_us;
    anchor_sys_time_us_ += static_cast<int64_t>(
        std::ceil(static_cast<double>(lag_us) / double{playback_rate_}));
  }
  max_media_time_us_ =
      std::max({anchor_media_pts_us_, max_media_time_us, max_media_time_us_});
  if (paused_) {
    pause_media_pts_us_ = anchor_media_pts_us_;
    pause_sys_time_us_ = reference_time_us;
  }
  AVE_LOG_IF(base::LS_INFO,
             base::AveConfig::GetInstance().render_sync_logs_enabled())
      << "Reanchor: previous_clock_us=" << current_pts_us
      << " observed_pts_us=" << observed_pts_us
      << " anchor_pts_us=" << anchor_media_pts_us_
      << " hold_us=" << anchor_sys_time_us_ - reference_time_us
      << " max_media_time_us=" << max_media_time_us_ << " paused=" << paused_;
}

int64_t AVSyncControllerImpl::GetMasterClock(int64_t unanchored_us) const {
  std::scoped_lock lock(mutex_);
  if (max_media_time_us_ == -1) {
    return unanchored_us;
  }
  return GetMasterClockLocked(GetCurrentSystemTimeUs());
}

int64_t AVSyncControllerImpl::GetPlaybackPosition() const {
  std::scoped_lock lock(mutex_);
  return max_media_time_us_ == -1
             ? seek_position_us_
             : GetMasterClockLocked(GetCurrentSystemTimeUs());
}

void AVSyncControllerImpl::OnVideoFrameRendered(int64_t pts_us, bool preview) {
  std::scoped_lock lock(mutex_);
  if (max_media_time_us_ != -1) {
    return;
  }
  if (clock_type_ == ClockType::kSystem) {
    anchor_media_pts_us_ = pts_us;
    anchor_sys_time_us_ = GetCurrentSystemTimeUs();
    max_media_time_us_ = std::max<int64_t>(0, pts_us);
    if (paused_) {
      pause_media_pts_us_ = pts_us;
      pause_sys_time_us_ = anchor_sys_time_us_;
    }
  } else if (preview && paused_) {
    seek_position_us_ = pts_us;
  }
}

int64_t AVSyncControllerImpl::GetMasterClockLocked(int64_t now_us) const {
  if (max_media_time_us_ == -1) {
    return 0;
  }
  if (paused_) {
    return pause_media_pts_us_;
  }

  const int64_t delta = std::max<int64_t>(0, now_us - anchor_sys_time_us_);
  const int64_t media_time_us =
      anchor_media_pts_us_ +
      static_cast<int64_t>(static_cast<double>(delta) * double{playback_rate_});
  return clock_type_ == ClockType::kAudio
             ? std::min(media_time_us, max_media_time_us_)
             : media_time_us;
}

void AVSyncControllerImpl::SetPlaybackRate(float rate) {
  std::scoped_lock lock(mutex_);
  if (rate < 0.0f) {
    rate = 0.0f;  // Clamp to non-negative
  }
  if (rate != playback_rate_ && clock_type_ == ClockType::kSystem &&
      max_media_time_us_ != -1 && !paused_) {
    const int64_t now_us = GetCurrentSystemTimeUs();
    anchor_media_pts_us_ = GetMasterClockLocked(now_us);
    anchor_sys_time_us_ = now_us;
  }
  playback_rate_ = rate;
}

float AVSyncControllerImpl::GetPlaybackRate() const {
  std::scoped_lock lock(mutex_);
  return playback_rate_;
}

void AVSyncControllerImpl::SetClockType(ClockType type) {
  std::scoped_lock lock(mutex_);
  clock_type_ = type;
}

IAVSyncController::ClockType AVSyncControllerImpl::GetClockType() const {
  std::scoped_lock lock(mutex_);
  return clock_type_;
}

void AVSyncControllerImpl::Pause() {
  std::scoped_lock lock(mutex_);
  if (!paused_) {
    // Record the pause anchor
    pause_sys_time_us_ = GetCurrentSystemTimeUs();
    pause_media_pts_us_ = GetMasterClockLocked(pause_sys_time_us_);
    paused_ = true;
  }
}

void AVSyncControllerImpl::Resume() {
  std::scoped_lock lock(mutex_);
  if (paused_) {
    const int64_t now_us = GetCurrentSystemTimeUs();
    // Adjust anchor to account for pause duration
    anchor_sys_time_us_ =
        now_us + std::max<int64_t>(0, anchor_sys_time_us_ - pause_sys_time_us_);
    anchor_media_pts_us_ = pause_media_pts_us_;
    paused_ = false;
  }
}

void AVSyncControllerImpl::Reset() {
  std::scoped_lock lock(mutex_);
  anchor_media_pts_us_ = 0;
  anchor_sys_time_us_ = 0;
  max_media_time_us_ = -1;
  paused_ = false;
  pause_sys_time_us_ = 0;
  pause_media_pts_us_ = 0;
  seek_position_us_ = 0;
  playback_rate_ = 1.0f;
  clock_type_ = ClockType::kAudio;
}

void AVSyncControllerImpl::ResetForSeek(int64_t target_us) {
  std::scoped_lock lock(mutex_);
  max_media_time_us_ = -1;
  paused_ = true;
  pause_sys_time_us_ = GetCurrentSystemTimeUs();
  anchor_sys_time_us_ = pause_sys_time_us_;
  pause_media_pts_us_ = 0;
  seek_position_us_ = target_us;
}

}  // namespace player
}  // namespace ave
