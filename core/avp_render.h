/*
 * avp_render.h
 * Copyright (C) 2025 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AVE_AVP_AVP_RENDER_H_H_
#define AVE_AVP_AVP_RENDER_H_H_

#include <condition_variable>
#include <memory>
#include <queue>
#include <type_traits>

#include "base/task_util/task_runner.h"
#include "base/task_util/task_runner_factory.h"
#include "base/thread_annotation.h"
#include "media/foundation/media_frame.h"
#include "media/foundation/message.h"

#include "../api/player_interface.h"

namespace ave {
namespace player {

struct RenderEvent {
  virtual ~RenderEvent() = default;
  // rendered is true if the audio frame is rendered to sink or video frame is
  // too late rendered is false if the video frame need be rendered by source
  // Returns whether the requested output submission succeeded.
  virtual bool OnRenderEvent(bool render) = 0;
};

namespace avp_render_impl {

template <typename Closure>
class ClosureEvent : public RenderEvent {
 public:
  explicit ClosureEvent(Closure&& closure)
      : closure_(std::forward<Closure>(closure)) {}

 private:
  bool OnRenderEvent(bool render) override {
    if constexpr (std::is_same_v<std::invoke_result_t<Closure&, bool>, bool>) {
      return closure_(render);
    } else {
      closure_(render);
      return render;
    }
  }
  std::decay_t<Closure> closure_;
};

template <typename Closure>
std::unique_ptr<RenderEvent> ToRenderEvent(Closure&& closure) {
  return std::make_unique<avp_render_impl::ClosureEvent<Closure>>(
      std::forward<Closure>(closure));
}

}  // namespace avp_render_impl

/**
 * @brief Base class for AV rendering components (Video, Audio, Subtitle).
 *        Provides timestamp management and frame rendering scheduling.
 */
class AVPRender {
 public:
  /**
   * @brief Constructs AVPRender with task runner and sync controller.
   * @param task_runner_factory Factory for creating task runners.
   * @param avsync_controller Pointer to the AV sync controller.
   */
  AVPRender(base::TaskRunnerFactory* task_runner_factory,
            IAVSyncController* avsync_controller);

  virtual ~AVPRender();

  /**
   * @brief Renders a media frame with proper timing.
   * @param frame The media frame to render.
   * @param render_event The event to be called when the frame is rendered.
   */
  void RenderFrame(std::shared_ptr<media::MediaFrame> frame,
                   std::unique_ptr<RenderEvent> render_event = nullptr)
      NO_THREAD_SAFETY_ANALYSIS;

  /**
   * @brief Renders a media frame with proper timing.
   * @param frame The media frame to render.
   * @param closure The closure to be called when the frame is rendered.
   */
  template <class Closure>
    requires(!std::is_convertible_v<Closure, std::unique_ptr<RenderEvent>>)
  void RenderFrame(std::shared_ptr<media::MediaFrame> frame,
                   Closure&& closure) {
    RenderFrame(std::move(frame),
                avp_render_impl::ToRenderEvent(std::forward<Closure>(closure)));
  }

  /**
   * @brief Gets the current timestamp.
   * @return Current timestamp in microseconds.
   */
  int64_t GetCurrentTimeStamp() const EXCLUDES(mutex_);

  /**
   * @brief Returns the number of frames currently in the render queue.
   * Used by producers (e.g. passthrough decoder) for back-pressure.
   */
  size_t QueueSize() const EXCLUDES(mutex_);

  /**
   * @brief Starts the renderer.
   */
  virtual void Start() EXCLUDES(mutex_);
  void StartPaused() EXCLUDES(mutex_);
  // Stop accepting frames until the decoder has acknowledged its flush.
  virtual void SuspendForSeek() EXCLUDES(mutex_);

  /**
   * @brief Stops the renderer.
   */
  virtual void Stop() EXCLUDES(mutex_);
  // Final worker-thread barrier; invoke while the derived renderer is alive.
  void Shutdown();
  void PreviewOneFrame(std::shared_ptr<media::Message> presented = nullptr);
  void LogNextSeekFrame(int64_t seek_id) EXCLUDES(mutex_);

  /**
   * @brief Pauses the renderer.
   */
  virtual void Pause() EXCLUDES(mutex_);

  /**
   * @brief Resumes the renderer.
   */
  virtual void Resume() EXCLUDES(mutex_);

  /**
   * @brief Flushes all pending frames.
   */
  virtual void Flush() EXCLUDES(mutex_);

  /**
   * @brief Enables or disables A/V sync. When disabled, frames are rendered
   *        immediately without checking the master clock (useful for file
   * output or testing where real-time pacing is not required).
   * @param enabled True to enable A/V sync (default), false to disable.
   */
  void SetSyncEnabled(bool enabled) EXCLUDES(mutex_) {
    std::scoped_lock l(mutex_);
    sync_enabled_ = enabled;
  }

  /**
   * @brief Checks if the renderer is running.
   * @return True if running, false otherwise.
   */
  bool IsRunning() const EXCLUDES(mutex_) {
    std::scoped_lock l(mutex_);
    return running_;
  }

  /**
   * @brief Checks if the renderer is paused.
   * @return True if paused, false otherwise.
   */
  bool IsPaused() const EXCLUDES(mutex_) {
    std::scoped_lock l(mutex_);
    return paused_;
  }

 protected:
  virtual bool HasOutput() const REQUIRES(mutex_) { return true; }

  struct QueueEntry {
    std::shared_ptr<media::MediaFrame> frame;
    std::unique_ptr<RenderEvent> render_event;
  };

  /**
   * @brief Internal frame rendering method to be implemented by subclasses.
   * @param frame The frame to render.
   * @param consumed Output parameter indicating if the frame was consumed.
   * @return Next frame delay in microseconds, or 0 if no more frames.
   */
  virtual uint64_t RenderFrameInternal(
      std::shared_ptr<media::MediaFrame>& frame,
      bool& consumed) = 0;

  /**
   * @brief Gets the AV sync controller.
   * @return Pointer to the AV sync controller.
   */
  IAVSyncController* GetAVSyncController() const REQUIRES(mutex_) {
    return avsync_controller_;
  }

  void ResumeLocked() REQUIRES(mutex_);

  bool IsRunningLocked() const REQUIRES(mutex_) { return running_; }

  bool IsPausedLocked() const REQUIRES(mutex_) { return paused_; }

  mutable std::mutex mutex_;
  std::unique_ptr<base::TaskRunner> task_runner_;

 private:
  /**
   * @brief Schedules the next frame from the queue for rendering.
   */
  void ScheduleNextFrame(uint32_t delay_us = 0) REQUIRES(mutex_);

  /**
   * @brief Handles the scheduled render task.
   * @param update_generation The generation when the task was scheduled.
   */
  void OnRenderTask(int64_t update_generation) EXCLUDES(mutex_);

  /**
   * @brief Releases a frame from the queue.
   * @param entry The queue entry to release.
   * @param render Whether to render the frame.
   */
  static bool ReleaseFrame(QueueEntry& entry, bool render);
  void ConsumeFrame(bool establish_video_clock = false) REQUIRES(mutex_);

  IAVSyncController* avsync_controller_ GUARDED_BY(mutex_);
  int64_t update_generation_ GUARDED_BY(mutex_);
  bool running_ GUARDED_BY(mutex_);
  bool paused_ GUARDED_BY(mutex_);
  std::shared_ptr<media::Message> preview_presented_ GUARDED_BY(mutex_);
  bool preview_ GUARDED_BY(mutex_) = false;
  bool sync_enabled_ GUARDED_BY(mutex_) = true;
  // Count of frames actually rendered (not dropped). Used to skip sync-based
  // dropping for the very first frame, which may arrive late due to codec
  // startup latency while the audio clock has already advanced.
  size_t frames_rendered_count_ GUARDED_BY(mutex_) = 0;
  int64_t pending_seek_log_id_ GUARDED_BY(mutex_) = 0;

  static constexpr size_t kMaxQueueSize = 100;  // Prevent memory overflow
                                                // Frame queue management
  std::queue<QueueEntry> frame_queue_ GUARDED_BY(mutex_);
  std::condition_variable queue_cond_;
};

}  // namespace player
}  // namespace ave

#endif /* !AVE_AVP_AVP_RENDER_H_H_ */
