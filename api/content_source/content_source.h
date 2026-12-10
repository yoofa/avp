/*
 * content_source.h
 * Copyright (C) 2024 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef CONTENT_SOURCE_H
#define CONTENT_SOURCE_H

#include <memory>
#include <mutex>

#include "base/errors.h"

#include "media/foundation/media_frame.h"
#include "media/foundation/media_meta.h"

#include "../player_interface.h"

namespace ave {
namespace player {

using ave::media::MediaMeta;
using ave::media::MediaType;

class ContentSource {
 public:
  enum Flags : int32_t {
    FLAG_CAN_PAUSE = 1,
    FLAG_CAN_SEEK_BACKWARD = 2,  // the "10 sec back button"
    FLAG_CAN_SEEK_FORWARD = 4,   // the "10 sec forward button"
    FLAG_CAN_SEEK = 8,           // the "seek bar"
    FLAG_DYNAMIC_DURATION = 16,
    FLAG_SECURE = 32,  // Secure codec is required.
    FLAG_PROTECTED =
        64,  // The screen needs to be protected (screenshot is disabled).
  };

  class Notify {
   public:
    Notify() = default;
    virtual ~Notify() = default;

    /**
     * @brief Called when the content source is prepared and ready to start
     * playback.
     */
    virtual void OnPrepared(status_t err) = 0;

    /**
     *
     */
    virtual void OnFlagsChanged(int32_t flags) = 0;

    /**
     *
     */
    virtual void OnVideoSizeChanged(std::shared_ptr<MediaMeta>& format) = 0;

    /**
     * @brief Called when a seek operation is completed.
     */
    virtual void OnSeekComplete() {}

    /**
     * @brief Called when buffering of the content starts.
     */
    virtual void OnBufferingStart() {}

    /**
     * @brief Called to update the buffering progress.
     * @param percent The buffering progress in percentage.
     */
    virtual void OnBufferingUpdate(int percent) {}

    /**
     * @brief Called when buffering of the content ends.
     */
    virtual void OnBufferingEnd() {}

    /**
     * @brief Called when the playback of the content is completed.
     */
    virtual void OnCompletion() = 0;

    /**
     * @brief Called when an error occurs during playback.
     * @param error The error code.
     */
    virtual void OnError(status_t error) = 0;

    /**
     * @brief Called when data needs to be fetched for a specific track.
     * @param stream_type The type of the track for which data needs to be
     * fetched.
     */
    virtual void OnFetchData(MediaType stream_type) = 0;
    virtual void OnSubtitleTracksChanged() {}
  };

  ContentSource() = default;
  virtual ~ContentSource() = default;

  /**
   * @brief Sets the notify object for the content source.
   *
   * This function sets the notify object for the content source. The notify
   * object is responsible for receiving notifications from the content source.
   *
   * The source holds a weak reference. Each callback must lock it through
   * notify() before use, so the player can retire a session independently.
   */
  void SetNotify(const std::shared_ptr<Notify>& callback) {
    std::scoped_lock lock(notify_mutex_);
    notify_ = callback;
  }

  /**
   * @brief Prepare the content source for playback.
   */
  virtual void Prepare() = 0;

  /**
   * @brief Start playback.
   */
  virtual void Start() = 0;

  /**
   * @brief Stop playback.
   */
  virtual void Stop() = 0;

  /**
   * @brief Pause playback.
   */
  virtual void Pause() = 0;

  /**
   * @brief Resume playback.
   */
  virtual void Resume() = 0;

  /**
   * @brief Dequeues an access unit from the specified track.
   * @param track_type The media type of the track.
   * @param access_unit The output parameter to store the dequeued access unit.
   * @return The status of the operation.
   */
  virtual status_t DequeueAccessUnit(
      MediaType track_type,
      std::shared_ptr<ave::media::MediaFrame>& access_unit) = 0;

  /**
   * @brief Retrieves the media format associated with the content source.
   *
   * This function returns a shared pointer to the `MediaMeta` object that
   * represents the format of the media content provided by the content source.
   *
   * @return A shared pointer to the `MediaMeta` object representing the media
   * format.
   */
  virtual std::shared_ptr<MediaMeta> GetFormat() = 0;

  /**
   * @brief Gets the duration of the content source.
   * @param duration_us The output parameter to store the duration in
   * microseconds.
   * @return The status of the operation.
   */
  virtual status_t GetDuration(int64_t* /* duration_us */) {
    return ave::INVALID_OPERATION;
  }

  /**
   * @brief Gets the number of tracks in the content source.
   * @return The number of tracks.
   */
  virtual size_t GetTrackCount() const { return 0; }

  /**
   * @brief Gets the media format of the specified track.
   * @param track_index The index of the track.
   * @return The media format of the track.
   */
  virtual std::shared_ptr<MediaMeta> GetTrackInfo(
      size_t /* track_index */) const {
    return {};
  }

  /**
   * @brief Gets the media format of the selected track of this type.
   * @param track_type The type of the track.
   * @return The same metadata object returned for the selected track's index,
   * or nullptr when no track of this type is selected.
   */
  virtual std::shared_ptr<MediaMeta> GetTrackInfo(
      MediaType /* track_type */) const {
    return {};
  }

  /**
   * @brief Selects or deselects the specified track.
   * @param track_index The index of the track.
   * @param select True to select the track, false to deselect.
   * @return The status of the operation.
   */
  virtual status_t SelectTrack(size_t /* track_index */, bool /* select */
  ) {
    return ave::INVALID_OPERATION;
  }

  // Sparse tracks with an independent index can start from the playhead.
  virtual status_t SelectTrackAt(size_t track_index,
                                 bool select,
                                 int64_t /* position_us */) {
    return SelectTrack(track_index, select);
  }

  /**
   * @brief Seeks to the specified time position.
   * @param seek_time_us The time position to seek to in microseconds.
   * @param mode The seek mode.
   * @return The final seek result. The Player calls this on its Source worker
   * and waits for it before completing the coordinated Seek. An asynchronous
   * source must wait for its own seek work before returning.
   */
  virtual status_t SeekTo(int64_t /* seek_time_us */, SeekMode /* mode */) {
    return ave::INVALID_OPERATION;
  }

  /**
   * @brief Checks if the content source is streaming.
   * @return True if the content source is streaming, false otherwise.
   */
  virtual bool IsStreaming() const { return false; }

  /**
   * @brief Feeds more ES data to the content source.
   * @return The status of the operation.
   */
  virtual status_t FeedMoreESData() { return ave::INVALID_OPERATION; }

 protected:
  std::shared_ptr<Notify> notify() const {
    std::scoped_lock lock(notify_mutex_);
    return notify_.lock();
  }

 private:
  mutable std::mutex notify_mutex_;
  std::weak_ptr<Notify> notify_;
};

}  // namespace player
}  // namespace ave

#endif  // CONTENT_SOURCE_H
