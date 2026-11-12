/*
 * avp_decoder_base.h
 * Copyright (C) 2022 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AVP_DECODER_BASE_H
#define AVP_DECODER_BASE_H

#include "media/foundation/handler.h"
#include "media/video/video_render.h"

#include "../api/content_source/content_source.h"
#include "avp_render.h"

using ::ave::media::Handler;
using ::ave::media::Looper;
using ::ave::media::Message;
using ::ave::media::VideoRender;

namespace ave {
namespace player {

class AVPDecoderBase : public Handler {
 public:
  enum {
    kWhatDecoderError = 'decE',
    kWhatFlushComplete = 'fDon',
    kWhatShutdownComplete = 'sDon',
    kWhatPreviewComplete = 'pDon',
  };
  explicit AVPDecoderBase(std::shared_ptr<Message> notify,
                          std::shared_ptr<ContentSource> source,
                          std::shared_ptr<AVPRender> render = nullptr);
  ~AVPDecoderBase() override;

  void Init();
  void Configure(const std::shared_ptr<MediaMeta>& format);
  void SetParameters(const std::shared_ptr<Message>& parameters);
  status_t SetVideoRender(const std::shared_ptr<VideoRender> video_render);
  void Start();
  // synchronize pause
  void Pause();
  void PauseAsync();
  void Join();
  void Resume();
  void Preview();
  void Flush(int64_t seek_id = 0,
             media::MediaType stream_type = media::MediaType::UNKNOWN);
  void Shutdown();
  /// Synchronous shutdown: blocks until OnShutdown() has fully executed on
  /// the decoder looper thread (codec stopped, buffers cleared). Safe to call
  /// from any thread other than the decoder's own looper thread.
  void ShutdownSync();
  virtual void Stop() {}

 protected:
  enum {
    // internal event for public API
    kWhatConfigure = 'conf',
    kWhatSetParameters = 'setP',
    kWhatSetSynchronizer = 'setS',
    kWhatSetVideoRender = 'setV',
    kWhatStart = 'star',
    kWhatPause = 'paus',
    kWhatResume = 'resu',
    kWhatFlush = 'flus',
    kWhatShutdown = 'shuD',

    // internal input buffer event
    kWhatRequestInputBuffers = 'reqI',
  };

  // internal message handler function
  virtual void OnConfigure(const std::shared_ptr<MediaMeta>& format) = 0;
  virtual void OnSetParameters(const std::shared_ptr<Message>& params) = 0;
  virtual void OnSetVideoRender(
      const std::shared_ptr<VideoRender>& video_render) = 0;
  virtual void OnStart() = 0;
  virtual void OnPause() = 0;
  virtual void OnResume() = 0;
  virtual void OnPreview() { OnResume(); }
  virtual void OnFlush() = 0;
  virtual void OnShutdown() = 0;

  // run in handler thread
  void ReportError(status_t err);

  // input buffer flow
  void OnRequestInputBuffers();
  virtual bool DoRequestInputBuffers() = 0;

  // Handler
  void onMessageReceived(const std::shared_ptr<Message>& msg) override;

  std::shared_ptr<Message> notify_;
  std::shared_ptr<ContentSource> source_;
  std::shared_ptr<AVPRender> avp_render_;
  bool paused_;

 private:
  std::shared_ptr<Looper> looper_;

  // request_input_buffers_pending_ always accessed from the same thread
  bool request_input_buffers_pending_;
};

}  // namespace player
}  // namespace ave

#endif /* !AVP_DECODER_BASE_H */
