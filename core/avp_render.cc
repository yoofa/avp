/*
 * avp_render.cc
 * Copyright (C) 2025 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "avp_render.h"

#include <algorithm>
#include <limits>

#include "base/ave_config.h"
#include "base/logging.h"
#include "base/task_util/default_task_runner_factory.h"
#include "media/foundation/media_utils.h"

namespace ave {
namespace player {

namespace {
// Android surface codecs commonly return several output buffers together.
// A 100 ms limit turns that normal callback jitter into visible frame drops
// after a segment refill. Keep a bounded 150 ms tolerance: longer stalls are
// still caught up by dropping stale video rather than growing A/V latency.
constexpr int64_t kVideoDropThresholdUs = 150000;
constexpr uint32_t kWaitForAudioClockUs = 5000;
constexpr int64_t kUnanchoredClock = std::numeric_limits<int64_t>::min();
}  // namespace

AVPRender::AVPRender(base::TaskRunnerFactory* task_runner_factory,
                     IAVSyncController* avsync_controller)
    : task_runner_(std::make_unique<base::TaskRunner>(
          task_runner_factory->CreateTaskRunner(
              "AVPRender",
              base::TaskRunnerFactory::Priority::NORMAL))),
      avsync_controller_(avsync_controller),
      update_generation_(0),
      running_(false),
      paused_(false) {
  AVE_CHECK(avsync_controller_ != nullptr);
}

AVPRender::~AVPRender() {
  Stop();
}

void AVPRender::RenderFrame(std::shared_ptr<media::MediaFrame> frame,
                            std::unique_ptr<RenderEvent> render_event) {
  std::unique_lock<std::mutex> lock(mutex_);

  if (!running_) {
    // Decoder output may still arrive while shutdown is in progress.
    // Must fire the callback even for dropped frames so that the caller
    // (e.g. video decoder) releases its codec output buffer.  Without this
    // the codec exhausts all output slots and stalls permanently.
    if (render_event) {
      render_event->OnRenderEvent(false);
    }
    return;
  }

  if (!frame) {
    AVE_LOG(LS_WARNING) << "Received null frame";
    return;
  }

  const char* stream_tag =
      media::get_media_type_log_tag(frame->meta()->stream_type());

  // Check queue size to prevent memory overflow (do not drop EOS frames)
  while (running_ && frame_queue_.size() >= kMaxQueueSize &&
         !frame->meta()->eos()) {
    if (frame->meta()->stream_type() == media::MediaType::AUDIO) {
      AVE_LOG(LS_VERBOSE) << stream_tag
                          << " Frame queue full, waiting for space";
      queue_cond_.wait(lock);
    } else {
      // For video: drop oldest to show the most recent frame when behind.
      // Release the oldest frame's codec buffer via its callback.
      AVE_LOG(LS_WARNING) << stream_tag
                          << " Frame queue full, dropping oldest frame";
      ReleaseFrame(frame_queue_.front(), false);
      frame_queue_.pop();
    }
  }

  if (!running_) {
    if (render_event) {
      render_event->OnRenderEvent(false);
    }
    return;
  }

  // Add frame to queue
  bool was_empty = frame_queue_.empty();
  frame_queue_.push(QueueEntry{.frame = std::move(frame),
                               .render_event = std::move(render_event)});

  AVE_LOG(LS_VERBOSE) << stream_tag
                      << " RenderFrame: enqueued frame, queue_size="
                      << frame_queue_.size() << ", was_empty=" << was_empty
                      << ", paused=" << paused_ << ", running=" << running_;

  // Only schedule a new task when the queue was empty; if frames already
  // exist, the in-flight OnRenderTask will self-schedule after processing.
  if (!paused_ && was_empty) {
    ScheduleNextFrame();
  }
}

int64_t AVPRender::GetCurrentTimeStamp() const {
  std::scoped_lock lock(mutex_);
  if (avsync_controller_) {
    return avsync_controller_->GetMasterClock();
  }
  return 0;
}

size_t AVPRender::QueueSize() const {
  std::scoped_lock lock(mutex_);
  return frame_queue_.size();
}

void AVPRender::Start() {
  std::scoped_lock lock(mutex_);
  if (!running_) {
    running_ = true;
    paused_ = false;
    preview_ = false;

    // Start processing queued frames
    if (!frame_queue_.empty()) {
      ScheduleNextFrame();
    }
  }
}

void AVPRender::StartPaused() {
  std::scoped_lock lock(mutex_);
  running_ = true;
  paused_ = true;
  preview_ = false;
  frames_rendered_count_ = 0;
}

void AVPRender::SuspendForSeek() {
  Stop();
}

void AVPRender::Stop() {
  std::scoped_lock lock(mutex_);
  pending_seek_log_id_ = 0;
  if (running_) {
    running_ = false;
    paused_ = false;
    preview_ = false;
    update_generation_++;

    // Clear the frame queue
    while (!frame_queue_.empty()) {
      ReleaseFrame(frame_queue_.front(), false);
      frame_queue_.pop();
    }
    queue_cond_.notify_all();
  }
}

void AVPRender::LogNextSeekFrame(int64_t seek_id) {
  std::scoped_lock lock(mutex_);
  pending_seek_log_id_ = seek_id;
}

void AVPRender::PreviewOneFrame(std::shared_ptr<media::Message> presented) {
  std::scoped_lock lock(mutex_);
  preview_presented_ = std::move(presented);
  preview_ = true;
  paused_ = false;
  if (!frame_queue_.empty()) {
    ScheduleNextFrame();
  }
}

void AVPRender::Shutdown() {
  Stop();
  task_runner_.reset();
}

void AVPRender::Pause() {
  std::scoped_lock lock(mutex_);
  if (running_ && !paused_) {
    paused_ = true;
    update_generation_++;
    queue_cond_.notify_all();
  }
}

void AVPRender::Resume() {
  std::scoped_lock lock(mutex_);
  ResumeLocked();
}

void AVPRender::ResumeLocked() {
  if (running_ && (paused_ || preview_)) {
    paused_ = false;
    preview_ = false;

    // Resume processing queued frames
    if (!frame_queue_.empty()) {
      ScheduleNextFrame();
    }
    queue_cond_.notify_all();
  }
}

void AVPRender::Flush() {
  std::scoped_lock lock(mutex_);
  pending_seek_log_id_ = 0;
  update_generation_++;

  // Clear the frame queue
  while (!frame_queue_.empty()) {
    ReleaseFrame(frame_queue_.front(), false);
    frame_queue_.pop();
  }
  queue_cond_.notify_all();
}

void AVPRender::ScheduleNextFrame(uint32_t delay_us) {
  if (!task_runner_) {
    AVE_LOG(LS_ERROR) << "Task runner not available";
    return;
  }

  if (frame_queue_.empty()) {
    AVE_LOG(LS_VERBOSE) << "ScheduleNextFrame: queue empty, not scheduling";
    return;
  }

  update_generation_++;
  AVE_LOG(LS_VERBOSE) << media::get_media_type_log_tag(
                             frame_queue_.front().frame->meta()->stream_type())
                      << " ScheduleNextFrame: delay=" << delay_us
                      << "us, generation=" << update_generation_
                      << ", queue_size=" << frame_queue_.size();
  // Schedule the task with delay
  task_runner_->PostDelayedTask(
      [this, update_generation = update_generation_]() {
        // AVE_DCHECK_RUN_ON(task_runner_.get());  // TODO: Fix for test
        // environment
        OnRenderTask(update_generation);
      },
      delay_us);
}

void AVPRender::OnRenderTask(int64_t update_generation) {
  std::scoped_lock lock(mutex_);

  // Check if renderer is still in valid state
  if (!running_ || paused_) {
    AVE_LOG(LS_VERBOSE) << "OnRenderTask: not in valid state, running="
                        << running_ << ", paused=" << paused_;
    return;
  }

  if (update_generation != update_generation_) {
    AVE_LOG(LS_VERBOSE) << "OnRenderTask: stale task, generation="
                        << update_generation
                        << ", current=" << update_generation_;
    return;
  }

  if (frame_queue_.empty()) {
    AVE_LOG(LS_VERBOSE) << "OnRenderTask: queue empty";
    return;
  }

  if (!HasOutput()) {
    ReleaseFrame(frame_queue_.front(), false);
    frame_queue_.pop();
    queue_cond_.notify_all();
    if (!frame_queue_.empty()) {
      ScheduleNextFrame();
    }
    return;
  }

  uint64_t next_render_delay_us = 0;

  auto& entry = frame_queue_.front();
  auto& frame = entry.frame;
  const char* stream_tag =
      media::get_media_type_log_tag(frame->meta()->stream_type());
  bool consumed = true;

  if (frame->meta()->stream_type() == media::MediaType::AUDIO) {
    // For audio, render immediately and schedule next based on returned delay

    next_render_delay_us = RenderFrameInternal(frame, consumed);
    if (consumed) {
      ConsumeFrame();
    }
  } else {
    const bool first_frame = frames_rendered_count_ == 0;
    const int64_t clock_us =
        avsync_controller_->GetMasterClock(kUnanchoredClock);
    // Show the first frame while audio starts, then pace video to audio.
    if (sync_enabled_ && !preview_ && !first_frame &&
        clock_us == kUnanchoredClock &&
        avsync_controller_->GetClockType() ==
            IAVSyncController::ClockType::kAudio &&
        (!frame->meta()->eos() || frame->size() != 0)) {
      ScheduleNextFrame(kWaitForAudioClockUs);
      return;
    }
    const int64_t frame_pts_us = frame->meta()->pts().us_or(-1);
    const int64_t master_clock_us =
        clock_us == kUnanchoredClock ? -1 : clock_us;
    const int64_t late_us = sync_enabled_ && clock_us != kUnanchoredClock &&
                                    frame->meta()->pts().IsFinite()
                                ? clock_us - frame_pts_us
                                : 0;
    AVE_LOG_IF(LS_VERBOSE,
               base::AveConfig::GetInstance().render_sync_logs_enabled())
        << stream_tag << " OnRenderTask: frame pts=" << frame_pts_us
        << " late_us=" << late_us
        << " rendered_count=" << frames_rendered_count_;
    if (!preview_ && sync_enabled_ && late_us > kVideoDropThresholdUs &&
        !first_frame) {
      // too late, drop the frame (only after at least one frame was rendered)
      AVE_LOG_IF(LS_INFO,
                 base::AveConfig::GetInstance().render_sync_logs_enabled())
          << stream_tag << " RenderSync: action=drop pts_us=" << frame_pts_us
          << " master_clock_us=" << master_clock_us << " late_us=" << late_us
          << " queue_size=" << frame_queue_.size();
      ReleaseFrame(entry, false);
      frame_queue_.pop();
      queue_cond_.notify_all();
    } else if (preview_ || late_us > -5000 || first_frame) {
      // Render if: not too early, OR this is the very first frame ever
      // (first frame may arrive "late" due to codec startup latency while
      // the audio clock has already advanced; always display first frame)
      if (first_frame && late_us > kVideoDropThresholdUs) {
        AVE_LOG(LS_WARNING)
            << stream_tag << " First frame is " << late_us
            << "us late (codec startup latency), rendering anyway";
      }
      AVE_LOG_IF(LS_INFO,
                 base::AveConfig::GetInstance().render_sync_logs_enabled())
          << stream_tag << " RenderSync: action=render pts_us=" << frame_pts_us
          << " master_clock_us=" << master_clock_us << " late_us=" << late_us
          << " queue_size=" << frame_queue_.size();
      RenderFrameInternal(frame, consumed);
      if (consumed) {
        ConsumeFrame(clock_us == kUnanchoredClock);
      }
    } else {
      // too early, schedule next frame
      const double rate =
          avsync_controller_ ? avsync_controller_->GetPlaybackRate() : 1.0;
      const double delay_us = rate > 0 ? -static_cast<double>(late_us) / rate
                                       : -static_cast<double>(late_us);
      next_render_delay_us = static_cast<uint32_t>(
          std::min(delay_us, double{std::numeric_limits<uint32_t>::max()}));
      AVE_LOG_IF(LS_INFO,
                 base::AveConfig::GetInstance().render_sync_logs_enabled())
          << stream_tag << " RenderSync: action=wait pts_us=" << frame_pts_us
          << " master_clock_us=" << master_clock_us << " late_us=" << late_us
          << " delay_us=" << next_render_delay_us
          << " queue_size=" << frame_queue_.size();
    }
  }
  if (preview_ && consumed) {
    if (auto done = std::move(preview_presented_)) {
      done->post();
    }
    preview_ = false;
    paused_ = true;
    return;
  }
  // Schedule next frame if queue is not empty
  if (!frame_queue_.empty()) {
    AVE_LOG(LS_VERBOSE) << stream_tag
                        << " OnRenderTask: scheduling next, queue_size="
                        << frame_queue_.size()
                        << ", delay=" << next_render_delay_us << "us";
    ScheduleNextFrame(next_render_delay_us);  // TODO: Fix for test environment
  } else {
    AVE_LOG(LS_VERBOSE)
        << stream_tag << " OnRenderTask: queue drained, waiting for new frames";
  }
}

void AVPRender::ConsumeFrame(bool establish_video_clock) {
  auto& entry = frame_queue_.front();
  const auto& frame = entry.frame;
  const bool rendered = ReleaseFrame(entry, true);
  const bool rendered_sample =
      rendered && (!frame->meta()->eos() || frame->size() != 0);
  if (establish_video_clock && rendered_sample &&
      frame->meta()->stream_type() == media::MediaType::VIDEO &&
      frame->meta()->pts().IsFinite()) {
    avsync_controller_->OnVideoFrameRendered(frame->meta()->pts().us(),
                                             preview_);
  }
  if (rendered_sample && pending_seek_log_id_ != 0) {
    AVE_LOG(LS_INFO) << media::get_media_type_log_tag(
                            frame->meta()->stream_type())
                     << " [ave_seek] Seek first frame rendered: id="
                     << pending_seek_log_id_
                     << " pts_us=" << frame->meta()->pts().us_or(-1)
                     << " clock_us=" << avsync_controller_->GetMasterClock(-1);
    pending_seek_log_id_ = 0;
  }
  frame_queue_.pop();
  if (rendered_sample) {
    ++frames_rendered_count_;
  }
  queue_cond_.notify_all();
}

bool AVPRender::ReleaseFrame(QueueEntry& entry, bool render) {
  return entry.render_event ? entry.render_event->OnRenderEvent(render)
                            : render;
}

}  // namespace player
}  // namespace ave
