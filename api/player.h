/*
 * player.h
 * Copyright (C) 2024 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef PLAYER_H
#define PLAYER_H

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "base/data_source/data_source.h"
#include "base/errors.h"
#include "base/net/http/http_provider.h"
#include "media/audio/audio_device.h"
#include "media/codec/codec_factory.h"
#include "media/foundation/media_meta.h"
#include "media/modules/demuxer/demuxer_factory.h"
#include "media/video/video_render.h"

#include "content_source/content_source.h"
#include "content_source/content_source_factory.h"
#include "player_interface.h"
#include "subtitle_output.h"

namespace ave {
namespace player {

using ave::base::DataSource;
using ave::base::net::HTTPProvider;

/**
 * @brief Policy for audio passthrough (compressed audio direct output).
 *
 * ALWAYS_PCM:          Always decode to PCM (default, current behavior).
 * PREFER_PASSTHROUGH:  Try passthrough if device supports it, fall back to PCM.
 * AUTO:                Try Dolby/DTS passthrough only if the device supports
 * it.
 */
enum class AudioPassthroughPolicy : uint8_t {
  ALWAYS_PCM = 0,
  PREFER_PASSTHROUGH = 1,
  AUTO = 2,
};

enum class TunnelPlaybackConfig : uint8_t {
  OFF = 0,
  AUTO = 1,
  PREFER = 2,
  FORCE = 3,
};

/**
 * @brief The Player class represents a media player.
 */
class Player {
 public:
  /**
   * @brief The Builder class is used to construct a Player object.
   */
  class Builder {
   public:
    /**
     * @brief Constructs a Builder object.
     */
    Builder() = default;

    /**
     * @brief Destroys the Builder object.
     */
    ~Builder() = default;

    /**
     * @brief Sets the content source factory for the player.
     * @param content_source_factory The content source factory to set.
     */
    Builder& setContentSourceFactory(
        std::shared_ptr<ContentSourceFactory> content_source_factory) {
      content_source_factory_ = std::move(content_source_factory);
      return *this;
    }

    /**
     * @brief Sets the demuxer factory for the player.
     * @param demuxer_factory The demuxer factory to set.
     */
    Builder& setDemuxerFactory(
        std::shared_ptr<media::DemuxerFactory> demuxer_factory) {
      demuxer_factory_ = std::move(demuxer_factory);
      return *this;
    }

    /**
     * @brief Sets the codec factory for the player.
     * @param codec_factory The codec factory to set.
     * @return A reference to the Builder object.
     */
    Builder& setCodecFactory(
        std::shared_ptr<ave::media::CodecFactory> codec_factory) {
      codec_factory_ = std::move(codec_factory);
      return *this;
    }

    /**
     * @brief Sets the audio device for the player.
     * @param audio_device The audio device to use.
     * @return A reference to the Builder object.
     */
    Builder& setAudioDevice(
        std::shared_ptr<ave::media::AudioDevice> audio_device) {
      audio_device_ = std::move(audio_device);
      return *this;
    }

    Builder& setAudioDeviceFactory(
        std::shared_ptr<ave::media::AudioDevice> audio_device) {
      return setAudioDevice(std::move(audio_device));
    }

    /**
     * @brief Sets whether A/V synchronization is enabled.
     * @param enabled True to enable sync-based pacing, false to render
     *        immediately.
     * @return A reference to the Builder object.
     */
    Builder& setSyncEnabled(bool enabled) {
      sync_enabled_ = enabled;
      return *this;
    }

    /**
     * @brief Sets the audio passthrough policy.
     * @param policy The passthrough policy to use for the player lifetime.
     * @return A reference to the Builder object.
     */
    // Wrap raw AAC-LC access units in ADTS for non-tunneled offload.
    // Disabled by default. Existing ADTS frames are preserved.
    Builder& setAacOffloadAdtsEnabled(bool enabled) {
      aac_offload_adts_enabled_ = enabled;
      return *this;
    }

    Builder& setAudioPassthroughPolicy(AudioPassthroughPolicy policy) {
      passthrough_policy_ = policy;
      return *this;
    }

    Builder& setTunnelPlaybackConfig(TunnelPlaybackConfig config) {
      tunnel_playback_config_ = config;
      return *this;
    }

    /** Supplies a preallocated audio session ID. Zero leaves it unset. */
    Builder& setAudioSessionId(int32_t session_id) {
      audio_session_id_ = session_id;
      return *this;
    }

    /** Sets whether the player should run in audio-only mode. */
    Builder& setAudioOnly(bool audio_only) {
      audio_only_ = audio_only;
      return *this;
    }

    /** Sets preferred subtitle language tags in priority order. */
    Builder& setPreferredSubtitleLanguages(std::vector<std::string> languages) {
      preferred_subtitle_languages_ = std::move(languages);
      return *this;
    }

    Builder& setHttpProvider(std::shared_ptr<HTTPProvider> http_provider) {
      http_provider_ = std::move(http_provider);
      return *this;
    }

    /**
     * @brief Builds and returns a shared pointer to a Player object.
     * @return A shared pointer to a Player object.
     */
    std::shared_ptr<Player> build();

   private:
    std::shared_ptr<ContentSourceFactory> content_source_factory_;
    std::shared_ptr<media::DemuxerFactory> demuxer_factory_;
    std::shared_ptr<ave::media::CodecFactory> codec_factory_;
    std::shared_ptr<ave::media::AudioDevice> audio_device_;
    std::shared_ptr<HTTPProvider> http_provider_;
    bool sync_enabled_ = true;
    bool aac_offload_adts_enabled_ = false;
    AudioPassthroughPolicy passthrough_policy_ =
        AudioPassthroughPolicy::ALWAYS_PCM;
    bool audio_only_ = false;
    TunnelPlaybackConfig tunnel_playback_config_ = TunnelPlaybackConfig::OFF;
    int32_t audio_session_id_ = 0;
    std::vector<std::string> preferred_subtitle_languages_;
  };

  /**
   * @brief The Listener class is the base class for player event listeners.
   */
  class Listener {
   protected:
    /**
     * @brief Constructs a Listener object.
     */
    Listener() = default;

    /**
     * @brief Destroys the Listener object.
     */
    virtual ~Listener() = default;

   public:
    /**
     * @brief Called when the player is prepared and ready for playback.
     * @param err OK on success, or an error code on failure.
     */
    virtual void OnPrepared(status_t err) {}

    virtual void OnSubtitleTracksChanged() {}
    virtual void OnSubtitleError(int32_t /*id*/, status_t /*error*/) {}

    virtual void OnDataSourceSet(status_t err) {}

    /**
     * @brief Called when playback reaches the end of stream.
     */
    virtual void OnCompletion() {}

    /**
     * @brief Called when an error occurs during playback.
     * @param error The error code.
     */
    virtual void OnError(status_t error) {}

    /**
     * @brief Called when a seek operation is completed.
     */
    virtual void OnSeekComplete() {}

    /**
     * @brief Called to report buffering progress.
     * @param percent The buffering progress in percentage (0-100).
     */
    virtual void OnBufferingUpdate(int percent) {}

    /**
     * @brief Called when the video size changes.
     * @param width The new video width in pixels.
     * @param height The new video height in pixels.
     */
    virtual void OnVideoSizeChanged(int width, int height) {}

    /**
     * @brief Called to report informational events.
     * @param what The info type code.
     * @param extra Extra info code, specific to the info type.
     */
    virtual void OnInfo(int what, int extra) {}
  };

  /**
   * @brief Constructs a Player object.
   */
  Player() = default;

  /**
   * @brief Destroys the Player object.
   */
  virtual ~Player() = default;

  /**
   * @brief Initializes the player.
   * @return The status of the initialization.
   */
  virtual status_t Init() = 0;

  /**
   * @brief Sets the listener for player events.
   * @param listener The listener to set.
   * @return The status of the operation.
   */
  virtual status_t SetListener(std::shared_ptr<Listener> listener) = 0;

  /**
   * @brief Sets the data source for the player using a URL.
   * @param url The URL of the data source.
   * @param headers The headers to use for the http connection.
   * @return The status of the operation.
   */
  virtual status_t SetDataSource(
      const char* url,
      const std::unordered_map<std::string, std::string>& headers) = 0;

  /**
   * @brief Sets the data source for the player using a file descriptor.
   * @param fd The file descriptor of the data source.
   * @param offset The offset within the file.
   * @param length The length of the data.
   * @return The status of the operation.
   */
  virtual status_t SetDataSource(int fd, int64_t offset, int64_t length) = 0;

  /**
   * @brief Sets the data source for the player using a custom data source
   * object.
   * @param source The custom data source object.
   * @return The status of the operation.
   */
  virtual status_t SetDataSource(std::shared_ptr<DataSource> source) = 0;

  /**
   * @brief Sets the data source for the player using a custom content source
   * object.
   * @param source The custom content source object.
   * @return The status of the operation.
   */
  virtual status_t SetDataSource(std::shared_ptr<ContentSource> source) = 0;

  /**
   * @brief Sets the video render for the player.
   * @param video_render The video render to set.
   * @return The status of the operation.
   */
  virtual status_t SetVideoRender(
      std::shared_ptr<ave::media::VideoRender> video_render) = 0;

  /**
   * @brief Prepares the player for playback.
   * @return The status of the preparation.
   */
  // Core controls submit commands. OK means accepted by the queue; legality
  // is decided on the Player Looper. Invalid/repeated commands are no-ops.
  // Preparing + Start remembers intent; a subsequent Pause cancels it.
  virtual status_t Prepare() = 0;

  /**
   * @brief Starts playback.
   * @return The status of the operation.
   */
  virtual status_t Start() = 0;

  /**
   * @brief Stops playback.
   * @return The status of the operation.
   */
  virtual status_t Stop() = 0;

  /**
   * @brief Synchronous stop: blocks the calling thread until the player has
   *        fully stopped (renders halted, decoders shut down). Must NOT be
   *        called from the player's internal looper thread.
   * @return The status of the operation.
   */
  virtual status_t StopSync() = 0;

  /**
   * @brief Prepares the player for destruction by stopping and joining the
   *        internal looper thread from the caller's thread. Must be called
   *        before the last shared_ptr to this player is released to prevent
   *        a self-join deadlock when ~Player() is triggered from the looper.
   *        Listener callbacks run on that thread; hand off Release to an
   *        external owner. Calls from the player looper are rejected.
   */
  virtual void Release() = 0;

  /**
   * @return The status of the operation.
   */
  virtual status_t Pause() = 0;

  /**
   * @brief Resumes playback.
   * @return The status of the operation.
   */
  virtual status_t Resume() = 0;

  /**
   * @brief Seeks to a specified position in the media.
   * @param msec The position to seek to, in milliseconds.
   * @param mode The seek mode.
   * @return The status of the operation.
   */
  virtual status_t SeekTo(int msec, SeekMode mode) = 0;

  /**
   * @brief Seeks to a specified position in the media using the default seek
   * mode.
   * @param msec The position to seek to, in milliseconds.
   * @return The status of the operation.
   */
  status_t SeekTo(int msec) {
    return SeekTo(msec, SeekMode::SEEK_PREVIOUS_SYNC);
  }

  /**
   * @brief Resets the player to its uninitialized state.
   * @return The status of the operation.
   */
  virtual status_t Reset() = 0;

  /**
   * @brief Gets the last published duration, without calling ContentSource.
   * Unavailable before Prepare completes and after cleanup begins.
   * Dynamic values update on Source metadata hints, not on every query.
   * @param msec Output parameter for duration in milliseconds.
   * @return OK on success, or an error code.
   */
  virtual status_t GetDuration(int* msec) = 0;

  /**
   * @brief Gets the current playback position.
   * @param msec Output parameter for position in milliseconds.
   * @return OK on success, or an error code.
   */
  virtual status_t GetCurrentPosition(int* msec) = 0;

  /**
   * @brief Returns whether the player is currently playing.
   * @return True if playing, false otherwise.
   */
  virtual bool IsPlaying() const = 0;
  // Nonblocking, thread-safe snapshot. A just-submitted command may not yet
  // be reflected in this value. Release is outside the playback state machine.
  virtual PlayerState GetState() const = 0;

  /**
   * @brief Gets the video width in pixels.
   * @return The video width, or 0 if not available.
   */
  virtual int GetVideoWidth() const = 0;

  /**
   * @brief Gets the video height in pixels.
   * @return The video height, or 0 if not available.
   */
  virtual int GetVideoHeight() const = 0;

  /**
   * @brief Sets the playback rate.
   * @param rate The playback rate (1.0 = normal speed).
   * @return OK on success, or an error code.
   */
  virtual status_t SetPlaybackRate(float rate) = 0;

  /**
   * @brief Gets the current playback rate.
   * @return The current playback rate.
   */
  virtual float GetPlaybackRate() const = 0;

  /**
   * @brief Sets the volume for left and right channels.
   * @param left_volume Left channel volume (0.0 to 1.0).
   * @param right_volume Right channel volume (0.0 to 1.0).
   * @return OK on success, or an error code.
   */
  virtual status_t SetVolume(float left_volume, float right_volume) = 0;

  // Returns a reserved track ID, or a negative status. Loading is asynchronous.
  // For a VobSub pair, data is the IDX and companion is the SUB.
  int32_t AddSubtitleSource(std::string name,
                            std::shared_ptr<DataSource> data = {}) {
    return AddSubtitleSource(std::move(name), std::move(data), {});
  }
  virtual int32_t AddSubtitleSource(std::string name,
                                    std::shared_ptr<DataSource> data,
                                    std::shared_ptr<DataSource> companion) = 0;
  virtual status_t RemoveSubtitleSource(int32_t id) = 0;
  virtual status_t SetSubtitleOutput(
      std::shared_ptr<SubtitleOutput> output) = 0;
  virtual status_t SetSubtitleViewport(SubtitleViewport viewport) = 0;
  virtual status_t SetSubtitleDelay(int64_t delay_us) = 0;
  // GetTrackInfo enumerates dense indices. Select/remove use stable IDs.
  virtual size_t GetTrackCount() const = 0;

  /**
   * @brief Gets an independent copy of the last published track metadata.
   * Metadata is published at Prepare completion and Source update hints,
   * and cleared when session cleanup begins. Queries never call Source.
   * @param index The track index.
   * @param selected Optional output for whether the track was selected when
   * the metadata was published. False if the track is not found.
   * @param track_id Optional stable ID for SelectTrack and
   * RemoveSubtitleSource.
   * @return Shared pointer to MediaMeta, or nullptr if not found.
   */
  virtual std::shared_ptr<ave::media::MediaMeta>
  GetTrackInfo(size_t index, bool* selected, int32_t* track_id) const = 0;
  std::shared_ptr<ave::media::MediaMeta> GetTrackInfo(
      size_t index,
      bool* selected = nullptr) const {
    return GetTrackInfo(index, selected, nullptr);
  }

  /**
   * @brief Selects or deselects the specified track on Player Looper.
   * @param index The stable track ID.
   * @param select True to select, false to deselect.
   * @return The Source result, or INVALID_OPERATION in an invalid state.
   * Subtitle selections from a Player Looper callback are queued.
   */
  virtual status_t SelectTrack(size_t index, bool select) = 0;

 protected:
  /**
   * @brief Returns a weak pointer to the listener.
   * @return A weak pointer to the listener.
   */
  // std::weak_ptr<Listener>& listener() { return listener_; }

 private:
  // std::weak_ptr<Listener> listener_;
};

}  // namespace player
}  // namespace ave

#endif /* !PLAYER_H */
