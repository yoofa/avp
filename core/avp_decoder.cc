/*
 * avp_decoder.cc
 * Copyright (C) 2022 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */
#include "avp_decoder.h"

#include <unistd.h>

#include <strings.h>
#include <cstring>
#include <memory>

#include "base/ave_config.h"
#include "base/checks.h"
#include "base/logging.h"
#include "media/codec/codec_id.h"
#include "media/foundation/aac/aac_utils.h"
#include "media/foundation/media_errors.h"
#include "media/foundation/media_meta.h"
#include "media/foundation/media_mimes.h"
#include "media/foundation/media_utils.h"

#include "message_def.h"

namespace ave {
namespace player {

using ave::media::CodecId;

namespace {

// Keep several seconds of compressed input available to absorb HLS segment
// fetch latency, without draining every available segment into MediaCodec.
constexpr size_t kMaxQueuedVideoAccessUnits = 120;
constexpr size_t kMaxQueuedAudioAccessUnits = 96;

}  // namespace

AVPDecoder::AVPDecoder(std::shared_ptr<CodecFactory> codec_factory,
                       std::shared_ptr<Message> notify,
                       std::shared_ptr<ContentSource> source,
                       std::shared_ptr<AVPRender> render,
                       int32_t tunnel_audio_session_id)
    : AVPDecoderBase(notify, source, render),
      tunnel_audio_session_id_(tunnel_audio_session_id),
      codec_factory_(std::move(codec_factory)),
      is_audio_(false),
      eos_reached_(false),
      eos_sent_(false) {}

AVPDecoder::~AVPDecoder() {
  if (decoder_) {
    decoder_->Stop();
    decoder_->Release();
  }
}

// Each callback object captures its codec incarnation when installed. Queued
// callbacks from a retired codec cannot operate on replacement buffer indices.
class AVPDecoder::Callback : public CodecCallback {
 public:
  Callback(std::shared_ptr<Handler> handler, int64_t generation)
      : prototype_(std::make_shared<Message>(0, handler)) {
    prototype_->setInt64("codec_generation", generation);
  }
  void OnInputBufferAvailable(size_t index) override {
    Buffer(kWhatInputBufferAvailable, index);
  }
  void OnOutputBufferAvailable(size_t index) override {
    Buffer(kWhatOutputBufferAvailable, index);
  }
  void OnOutputFormatChanged(
      const std::shared_ptr<MediaMeta>& format) override {
    auto msg = Make(kWhatDecodingFormatChange);
    msg->setObject(kMediaMeta, format);
    msg->post();
  }
  void OnError(status_t error) override {
    auto msg = Make(kWhatDecodingError);
    msg->setInt32(kError, error);
    msg->post();
  }
  void OnFrameRendered(std::shared_ptr<Message> event) override {
    auto msg = Make(kWhatFrameRendered);
    msg->setMessage(kParameters, event);
    msg->post();
  }

 private:
  std::shared_ptr<Message> Make(uint32_t what) {
    auto msg = prototype_->dup();
    msg->setWhat(what);
    return msg;
  }
  void Buffer(uint32_t what, size_t index) {
    auto msg = Make(what);
    msg->setInt32(kIndex, static_cast<int32_t>(index));
    msg->post();
  }
  const std::shared_ptr<Message> prototype_;
};

void AVPDecoder::OnConfigure(const std::shared_ptr<MediaMeta>& format) {
  const auto err = ConfigureCodec(format);
  if (err != OK) {
    ReportError(err);
  }
}

status_t AVPDecoder::ConfigureCodec(const std::shared_ptr<MediaMeta>& format) {
  AVE_CHECK(format != nullptr);
  AVE_CHECK(decoder_ == nullptr);

  format_ = format;
  auto mime = format->mime();

  AVE_LOG(LS_VERBOSE) << media::get_media_type_log_tag(format->stream_type())
                      << " AVPDecoder::OnConfigure: mime=" << mime;

  is_audio_ = !strncasecmp("audio/", mime.c_str(), 6);
  auto codec_id = ave::media::MimeToCodecId(mime.c_str());

  if (codec_id == CodecId::AVE_CODEC_ID_NONE) {
    AVE_LOG(LS_ERROR) << "AVPDecoder::OnConfigure: unknown codec, mime="
                      << mime;
    return media::ERROR_UNSUPPORTED;
  }

  AVE_LOG(LS_VERBOSE) << "AVPDecoder::OnConfigure: codec_id="
                      << static_cast<int>(codec_id)
                      << ", creating decoder via factory for mime=" << mime;
  auto config = std::make_shared<ave::media::CodecConfig>();
  config->format = format;
  config->tunnel_audio_session_id = tunnel_audio_session_id_;
  config->info.mime = mime;
  config->info.media_type = is_audio_ ? MediaType::AUDIO : MediaType::VIDEO;
  if (video_render_) {
    config->video_render = video_render_;
    AVE_LOG(LS_VERBOSE) << "AVPDecoder::OnConfigure: video_render set: "
                        << video_render_.get();
  } else if (!is_audio_) {
    AVE_LOG(LS_WARNING)
        << "AVPDecoder::OnConfigure: video decoder has NO video_render set!";
  }

  decoder_ = codec_factory_->CreateCodec(*config);

  if (decoder_ == nullptr) {
    AVE_LOG(LS_ERROR) << "AVPDecoder::OnConfigure: decoder create failed"
                      << ", mime=" << mime;
    return media::ERROR_UNSUPPORTED;
  }

  AVE_LOG(LS_VERBOSE)
      << "AVPDecoder::OnConfigure: codec created, configuring...";

  status_t err = decoder_->Configure(config);

  if (err != ave::OK) {
    AVE_LOG(LS_ERROR) << "AVPDecoder::OnConfigure: Configure failed, err="
                      << err;
    decoder_.reset();
    return err;
  }

  if (tunnel_audio_session_id_ != 0 && !decoder_->IsTunneled()) {
    decoder_->Release();
    decoder_.reset();
    return media::ERROR_UNSUPPORTED;
  }
  first_tunnel_frame_rendered_ = false;
  AVE_LOG(LS_VERBOSE) << "AVPDecoder::OnConfigure: setting callback";
  auto callback =
      std::make_shared<Callback>(shared_from_this(), ++codec_generation_);
  if (const auto status = decoder_->SetCallback(callback.get()); status != OK) {
    decoder_->Release();
    decoder_.reset();
    return status;
  }
  callbacks_.push_back(std::move(callback));
  codec_state_ = CodecState::kConfigured;
  AVE_LOG(LS_VERBOSE) << "AVPDecoder::OnConfigure: complete";
  return OK;
}

void AVPDecoder::OnSetParameters(const std::shared_ptr<Message>& params) {
  if (decoder_) {
    // TODO: Implement parameter setting for codec
    AVE_LOG(LS_VERBOSE) << "OnSetParameters: " << params->what();
  }
}

void AVPDecoder::OnSetVideoRender(
    const std::shared_ptr<VideoRender>& video_render) {
  video_render_ = video_render;
  if (decoder_ && !is_audio_) {
    // decoder already configured, set video render
    // TODO: config video render on the fly, not support now
    // decoder_->SetVideoRender(video_render);
  }
}

void AVPDecoder::OnStart() {
  const auto err = StartCodec();
  if (err != OK) {
    ReportError(err);
    return;
  }
  OnRequestInputBuffers();
}

status_t AVPDecoder::StartCodec() {
  AVE_LOG(LS_VERBOSE) << "AVPDecoder::OnStart: is_audio=" << is_audio_;
  if (decoder_ == nullptr) {
    AVE_LOG(LS_ERROR) << "AVPDecoder::OnStart: no decoder";
    return UNKNOWN_ERROR;
  }

  if (codec_state_ != CodecState::kConfigured) {
    AVE_LOG(LS_ERROR) << "AVPDecoder::OnStart: invalid codec state="
                      << static_cast<int32_t>(codec_state_);
    return INVALID_OPERATION;
  }

  status_t err = decoder_->Start();

  if (err != ave::OK) {
    AVE_LOG(LS_ERROR) << "AVPDecoder::OnStart: Start failed, err=" << err;
    decoder_.reset();
    return err;
  }

  codec_state_ = CodecState::kRunning;
  return OK;
}

void AVPDecoder::OnPause() {
  if (codec_state_ != CodecState::kRunning) {
    return;
  }
  // MediaCodec::stop() tears down its configured state. Pause must keep the
  // codec started so Resume can continue using its outstanding buffers.
  codec_state_ = CodecState::kPaused;
  AVE_LOG(LS_VERBOSE) << "AVPDecoder::OnPause: codec kept running";
}

void AVPDecoder::OnResume() {
  preview_ = false;
  ResumeInternal();
}

void AVPDecoder::ResumeInternal() {
  if (codec_state_ != CodecState::kPaused) {
    return;
  }

  codec_state_ = CodecState::kRunning;
  AVE_LOG(LS_VERBOSE) << "AVPDecoder::OnResume: resuming queued codec buffers"
                      << ", input=" << pending_input_buffer_indices_.size()
                      << ", output=" << pending_output_buffer_indices_.size();

  auto pending_output_buffer_indices =
      std::move(pending_output_buffer_indices_);
  pending_output_buffer_indices_.clear();
  for (size_t index : pending_output_buffer_indices) {
    HandleAnOutputBuffer(index);
  }

  auto pending_input_buffer_indices = std::move(pending_input_buffer_indices_);
  pending_input_buffer_indices_.clear();
  for (size_t index : pending_input_buffer_indices) {
    HandleAnInputBuffer(index);
  }
  OnRequestInputBuffers();
}

void AVPDecoder::OnPreview() {
  preview_ = true;
  ResumeInternal();
}

void AVPDecoder::OnFlush() {
  // Existing backends have incompatible Flush restart contracts: the NDK
  // backend does not restart async mode, and SimpleCodec retains checked-out
  // buffer indices. Recreate the codec at this barrier so no old buffers can
  // cross a seek. Renderers and the logical player session are retained.
  const auto format = format_;
  OnShutdown();
  OnConfigure(format);
  if (codec_state_ == CodecState::kConfigured) {
    if (tunnel_audio_session_id_ != 0) {
      const auto err = StartCodec();
      if (err != OK) {
        ReportError(err);
      }
    } else {
      OnStart();
    }
    OnPause();
  }
  input_packet_queue_.clear();
  eos_reached_ = false;
  eos_sent_ = false;
}

void AVPDecoder::OnShutdown() {
  AVE_LOG(LS_VERBOSE) << "AVPDecoder::OnShutdown";
  preview_ = false;
  codec_state_ = CodecState::kStopping;
  if (decoder_) {
    // Suppress new NDK callback posts before the codec transitions out of
    // executing state. A callback already in flight is harmless: its queued
    // message observes kStopping and is ignored below.
    decoder_->SetCallback(nullptr);
    decoder_->Stop();
    decoder_->Release();
    decoder_.reset();
  }
  input_packet_queue_.clear();
  pending_input_buffer_indices_.clear();
  pending_output_buffer_indices_.clear();
  codec_state_ = CodecState::kStopped;
}

/////////////////////

bool AVPDecoder::DoRequestInputBuffers() {
  if (codec_state_ != CodecState::kRunning) {
    return false;
  }
  AVE_LOG(LS_VERBOSE) << "DoRequestInputBuffers: is_audio=" << is_audio_
                      << ", current_queue_size=" << input_packet_queue_.size();
  const size_t max_queued_access_units =
      is_audio_ ? kMaxQueuedAudioAccessUnits : kMaxQueuedVideoAccessUnits;
  status_t err = OK;
  while (err == OK && input_packet_queue_.size() < max_queued_access_units) {
    std::shared_ptr<MediaFrame> packet;
    err = source_->DequeueAccessUnit(
        is_audio_ ? MediaType::AUDIO : MediaType::VIDEO, packet);
    if (err == WOULD_BLOCK) {
      break;
    }

    if (err != OK) {
      if (err == media::ERROR_END_OF_STREAM) {
        if (!eos_reached_) {
          AVE_LOG(LS_INFO) << "End of stream reached";
        }
        eos_reached_ = true;
      } else {
        ReportError(err);
      }
      break;
    }
    input_packet_queue_.push_back(packet);
  }
  // Refill HLS before its packet sources run dry. FeedMoreESData() applies
  // its own duration-based high watermark, so this is cheap while buffered
  // data is sufficient and starts the next segment early when it is not.
  const status_t feed_err =
      eos_reached_ ? media::ERROR_END_OF_STREAM : source_->FeedMoreESData();
  const bool should_retry =
      err == WOULD_BLOCK &&
      input_packet_queue_.size() < max_queued_access_units && feed_err == OK;
  AVE_LOG(LS_VERBOSE) << "DoRequestInputBuffers done: queued="
                      << input_packet_queue_.size()
                      << ", should_retry=" << should_retry;
  return should_retry;
}

status_t AVPDecoder::FillCodecBuffer(
    const std::shared_ptr<CodecBuffer>& buffer) {
  if (input_packet_queue_.empty()) {
    return ave::OK;
  }
  auto packet = input_packet_queue_.front();

  const uint8_t* packet_data = packet->data();
  size_t packet_size = packet->size();

  if (const auto* audio = packet->meta()->stream_type() == MediaType::AUDIO
                              ? packet->audio_info()
                              : nullptr;
      is_audio_ && audio && audio->has_adts_header) {
    media::ADTSHeader adts_header{};
    if (media::ParseADTSHeader(packet_data, packet_size, &adts_header) == OK) {
      const size_t adts_header_size = adts_header.protection_absent ? 7 : 9;
      if (packet_size > adts_header_size) {
        packet_data += adts_header_size;
        packet_size -= adts_header_size;
        AVE_LOG(LS_VERBOSE)
            << "FillCodecBuffer: stripped ADTS header, payload_size="
            << packet_size;
      }
    }
  }

  if (packet_size > buffer->capacity()) {
    AVE_LOG(LS_ERROR) << "FillCodecBuffer: access unit is too large, size="
                      << packet_size
                      << ", codec_buffer_capacity=" << buffer->capacity();
    return media::ERROR_BUFFER_TOO_SMALL;
  }

  input_packet_queue_.pop_front();
  buffer->SetRange(0, packet_size);
  memcpy(buffer->data(), packet_data, packet_size);

  // Pass the PTS from input packet so the codec can stamp output frames
  auto meta = media::MediaMeta::CreatePtr(
      is_audio_ ? MediaType::AUDIO : MediaType::VIDEO,
      media::MediaMeta::FormatType::kSample);
  auto pkt_pts = packet->meta()->pts();
  meta->SetPts(pkt_pts);
  AVE_LOG_IF(LS_INFO, base::AveConfig::GetInstance().demuxer_logs_enabled())
      << "AVPDecoder input AU: type=" << static_cast<int32_t>(is_audio_)
      << " pts_us=" << pkt_pts.us_or(-1) << " size=" << packet_size;
  buffer->format() = meta;
  return ave::OK;
}

/************* CodecCallback event handler *************/
void AVPDecoder::HandleAnInputBuffer(size_t index) {
  AVE_LOG(LS_VERBOSE) << "HandleAnInputBuffer: index=" << index
                      << ", queue_size=" << input_packet_queue_.size()
                      << ", eos_reached=" << eos_reached_
                      << ", eos_sent=" << eos_sent_;
  if (codec_state_ == CodecState::kPaused) {
    pending_input_buffer_indices_.push_back(index);
    return;
  }
  if (codec_state_ != CodecState::kRunning) {
    AVE_LOG(LS_VERBOSE) << "HandleAnInputBuffer: ignoring stale callback";
    return;
  }
  if (decoder_ == nullptr) {
    AVE_LOG(LS_ERROR) << "HandleAnInputBuffer: decoder is nullptr";
    ReportError(ave::NO_INIT);
    return;
  }

  std::shared_ptr<CodecBuffer> codec_buffer;
  decoder_->GetInputBuffer(index, codec_buffer);
  if (codec_buffer == nullptr) {
    AVE_LOG(LS_ERROR) << "HandleAnInputBuffer: codec_buffer is nullptr";
    ReportError(ave::UNKNOWN_ERROR);
    return;
  }

  // Refill packet queue before filling the codec buffer
  OnRequestInputBuffers();

  if (input_packet_queue_.empty()) {
    if (eos_reached_) {
      if (!eos_sent_) {
        codec_buffer->SetRange(0, 0);
        if (!codec_buffer->format()) {
          codec_buffer->format() = MediaMeta::CreatePtr(
              is_audio_ ? MediaType::AUDIO : MediaType::VIDEO,
              MediaMeta::FormatType::kSample);
        }
        codec_buffer->format()->SetEos(true);
        AVE_LOG(LS_INFO) << "HandleAnInputBuffer: queuing EOS buffer index="
                         << index;
        status_t err = decoder_->QueueInputBuffer(index);
        if (err == OK) {
          eos_sent_ = true;
        } else {
          AVE_LOG(LS_ERROR) << "Queue EOS buffer failed: " << err;
          ReportError(err);
        }
      }
      return;
    }

    // No data yet; schedule a retry so we don't send an empty (EOS) buffer
    auto retry_msg =
        std::make_shared<Message>(kWhatRetryInputBuffer, shared_from_this());
    retry_msg->setInt64("codec_generation", codec_generation_);
    retry_msg->setInt32(kIndex, static_cast<int32_t>(index));
    retry_msg->post(5 * 1000LL);  // 5 ms
    return;
  }

  status_t fill_err = FillCodecBuffer(codec_buffer);
  if (fill_err != ave::OK) {
    ReportError(fill_err);
    return;
  }

  AVE_LOG(LS_VERBOSE) << "HandleAnInputBuffer: queuing buffer index=" << index
                      << ", size=" << codec_buffer->size();
  status_t err = decoder_->QueueInputBuffer(index);
  if (err != OK) {
    AVE_LOG(LS_ERROR) << "QueueInputBuffer failed: " << err;
    ReportError(err);
    return;
  }
}

void AVPDecoder::HandleAnOutputBuffer(size_t index) {
  AVE_LOG(LS_VERBOSE) << "HandleAnOutputBuffer: index=" << index;
  if (codec_state_ == CodecState::kPaused) {
    pending_output_buffer_indices_.push_back(index);
    return;
  }
  if (codec_state_ != CodecState::kRunning) {
    AVE_LOG(LS_VERBOSE) << "HandleAnOutputBuffer: ignoring stale callback";
    return;
  }
  if (decoder_ == nullptr) {
    AVE_LOG(LS_ERROR) << "HandleAnOutputBuffer: decoder is nullptr";
    ReportError(ave::NO_INIT);
    return;
  }

  if (tunnel_audio_session_id_ != 0) {
    decoder_->ReleaseOutputBuffer(index, false);
    return;
  }

  std::shared_ptr<CodecBuffer> buffer;
  status_t err = decoder_->GetOutputBuffer(index, buffer);
  if (err != OK) {
    ReportError(err);
    return;
  }

  if (buffer == nullptr) {
    AVE_LOG(LS_ERROR) << "HandleAnOutputBuffer: buffer is nullptr";
    ReportError(ave::UNKNOWN_ERROR);
    return;
  }

  std::shared_ptr<media::MediaFrame> frame;
  // Surface mode: codec renders directly to ANativeWindow; buffer has no data.
  bool is_surface_mode =
      !is_audio_ && (buffer->data() == nullptr || buffer->size() == 0);
  bool already_released = false;

  if (is_audio_) {
    AVE_LOG(LS_VERBOSE) << "HandleAnOutputBuffer[AUDIO]: copying buffer, "
                        << "data=" << reinterpret_cast<void*>(buffer->data())
                        << ", size=" << buffer->size();
    frame = media::MediaFrame::CreateSharedAsCopy(
        buffer->data(), buffer->size(), MediaType::AUDIO);
    AVE_LOG(LS_VERBOSE) << "HandleAnOutputBuffer[AUDIO]: frame created, "
                        << "frame=" << frame.get()
                        << ", frame_size=" << (frame ? frame->size() : 0);
    // Copy audio format metadata (sample rate, channels, PTS, etc.)
    if (buffer->format() && buffer->format()->sample_info()) {
      *frame->audio_info() = buffer->format()->sample_info()->audio();
      auto* ai = frame->audio_info();
      AVE_LOG(LS_VERBOSE) << "HandleAnOutputBuffer[AUDIO]: metadata copied, "
                          << "sr=" << (ai ? ai->sample_rate_hz : -1)
                          << ", pts=" << (ai ? ai->pts.us_or(-1) : -1);
    } else {
      AVE_LOG(LS_WARNING) << "HandleAnOutputBuffer[AUDIO]: no metadata in "
                          << "codec buffer, format=" << buffer->format().get();
    }
    // PCM data is fully copied — release the codec output buffer immediately
    // so the audio decoder is never starved of output slots while the render
    // queue drains at AAudio's pace.
    decoder_->ReleaseOutputBuffer(index, false);
    already_released = true;
    auto* ai = frame ? frame->audio_info() : nullptr;
    AVE_LOG(LS_VERBOSE) << "HandleAnOutputBuffer[AUDIO]: copied+released, "
                        << "pts=" << (ai ? ai->pts.us_or(-1) : -1)
                        << ", size=" << (frame ? frame->size() : 0);
  } else if (is_surface_mode) {
    // Surface mode: create a metadata-only frame for AV sync timing.
    // The actual rendering is done by ReleaseOutputBuffer(index, true).
    frame = media::MediaFrame::CreateShared(0, MediaType::VIDEO);
    if (buffer->format() && buffer->format()->sample_info()) {
      const auto& vinfo = buffer->format()->sample_info()->video();
      frame->meta()->SetWidth(vinfo.width);
      frame->meta()->SetHeight(vinfo.height);
      if (!vinfo.pts.IsMinusInfinity()) {
        frame->meta()->SetPts(vinfo.pts);
      }
    }
    AVE_LOG(LS_VERBOSE)
        << "HandleAnOutputBuffer: surface mode video frame, pts="
        << (frame ? frame->meta()->pts().us_or(-1) : -1);
  } else {
    // Buffer mode: copy the YUV pixel data from the codec buffer, then
    // immediately release the codec buffer so the OutputThread is unblocked.
    frame = media::MediaFrame::CreateSharedAsCopy(
        buffer->data(), buffer->size(), MediaType::VIDEO);
    if (buffer->format() && buffer->format()->sample_info()) {
      const auto& vinfo = buffer->format()->sample_info()->video();
      frame->meta()->SetWidth(vinfo.width);
      frame->meta()->SetHeight(vinfo.height);
      frame->meta()->SetStride(vinfo.stride > 0 ? vinfo.stride : vinfo.width);
      frame->meta()->SetPixelFormat(vinfo.pixel_format);
      if (!vinfo.pts.IsMinusInfinity()) {
        frame->meta()->SetPts(vinfo.pts);
      }
    }
    // Delay release of the codec buffer to throttle the decoder.
    // The render callback below will release it when the frame is consumed or
    // dropped.
    already_released = false;
    AVE_LOG(LS_VERBOSE) << "HandleAnOutputBuffer: buffer mode video frame, pts="
                        << (frame ? frame->meta()->pts().us_or(-1) : -1)
                        << ", size=" << (frame ? frame->size() : 0);
  }

  if (frame && buffer->format() && buffer->format()->eos()) {
    AVE_LOG(LS_INFO) << "HandleAnOutputBuffer: setting EOS flag on frame, pts="
                     << frame->meta()->pts().us_or(-1);
    frame->meta()->SetEos(true);
  }

  if (avp_render_) {
    AVE_LOG(LS_VERBOSE) << "HandleAnOutputBuffer: calling RenderFrame, "
                        << "is_audio=" << is_audio_
                        << ", surface_mode=" << is_surface_mode
                        << ", already_released=" << already_released;
    auto decoder = decoder_;
    bool is_eos = frame ? frame->meta()->eos() : false;
    auto notify = notify_->dup();
    auto is_audio = is_audio_;
    avp_render_->RenderFrame(frame, [decoder, index, is_surface_mode,
                                     already_released, is_eos, notify,
                                     is_audio](bool rendered) {
      bool submitted = rendered;
      if (!already_released) {
        // In both surface mode and buffer mode, release the output buffer
        // (with 'render=true' for surface mode). This throttles the codec
        // pipeline to the render queue speed.
        const status_t result =
            decoder->ReleaseOutputBuffer(index, is_surface_mode && rendered);
        if (is_surface_mode && result != OK) {
          submitted = false;
        }
      }
      if (is_eos) {
        AVE_LOG(LS_INFO) << "EOS frame rendered, notifying player, is_audio="
                         << is_audio;
        notify->setInt32(kWhat, kWhatEOS);
        notify->setInt32("is_audio", is_audio ? 1 : 0);
        notify->post();
      }
      return submitted;
    });
    AVE_LOG(LS_VERBOSE) << "HandleAnOutputBuffer: queuing frame to render, "
                        << "surface_mode=" << is_surface_mode << ", pts="
                        << (frame ? frame->meta()->pts().us_or(-1) : -1);
  } else {
    if (!already_released) {
      decoder_->ReleaseOutputBuffer(index, false);
    }
  }
  if (preview_) {
    preview_ = false;
    OnPause();
    auto done = notify_->dup();
    done->setInt32(kWhat, kWhatPreviewComplete);
    done->post();
  }
}

void AVPDecoder::HandleAnOutputFormatChanged(
    const std::shared_ptr<MediaMeta>& /*format*/) {
  if (codec_state_ != CodecState::kRunning &&
      codec_state_ != CodecState::kPaused) {
    return;
  }
  if (is_audio_) {
    auto notify = notify_->dup();
    notify->setInt32(kWhat, kWhatAudioOutputFormatChanged);
    // TODO: Fix MediaMeta inheritance issue
    notify->post();
  } else {
    auto notify = notify_->dup();
    notify->setInt32(kWhat, kWhatVideoSizeChanged);
    // TODO: Fix MediaMeta inheritance issue
    notify->post();
  }
}

void AVPDecoder::HandleAnCodecError(status_t err) {
  if (codec_state_ == CodecState::kStopping ||
      codec_state_ == CodecState::kStopped) {
    AVE_LOG(LS_VERBOSE) << "HandleAnCodecError: ignoring teardown error="
                        << err;
    return;
  }
  ReportError(err);
}

void AVPDecoder::onMessageReceived(const std::shared_ptr<Message>& msg) {
  int64_t generation = 0;
  if (msg->findInt64("codec_generation", &generation) &&
      generation != codec_generation_) {
    return;
  }
  switch (msg->what()) {
    case kWhatSetVideoRender: {
      std::shared_ptr<VideoRender> video_render;
      AVE_CHECK(msg->findObject(kVideoRender, video_render));
      OnSetVideoRender(video_render);
      break;
    }

    // codec notify event
    case kWhatInputBufferAvailable: {
      int32_t index = 0;
      AVE_CHECK(msg->findInt32("index", &index));
      HandleAnInputBuffer(index);
      break;
    }

    case kWhatOutputBufferAvailable: {
      int32_t index = 0;
      AVE_CHECK(msg->findInt32("index", &index));
      HandleAnOutputBuffer(index);
      break;
    }

    case kWhatDecodingFormatChange: {
      std::shared_ptr<MediaMeta> format;
      AVE_CHECK(msg->findObject(kMediaMeta, format));
      HandleAnOutputFormatChanged(format);
      break;
    }
    case kWhatDecodingError: {
      status_t err = 0;
      AVE_CHECK(msg->findInt32(kError, &err));
      HandleAnCodecError(err);
      break;
    }

    case kWhatRetryInputBuffer: {
      int32_t index = 0;
      AVE_CHECK(msg->findInt32(kIndex, &index));
      HandleAnInputBuffer(static_cast<size_t>(index));
      break;
    }

    case kWhatFrameRendered: {
      if (tunnel_audio_session_id_ == 0 || !decoder_) {
        break;
      }
      std::shared_ptr<Message> event;
      int64_t pts_us = 0;
      if (!msg->findMessage(kParameters, event) ||
          !event->findInt64("pts_us", &pts_us)) {
        break;
      }
      if (event->contains("eos")) {
        auto notify = notify_->dup();
        notify->setInt32(kWhat, kWhatEOS);
        notify->setInt32("is_audio", 0);
        notify->post();
      } else if (!first_tunnel_frame_rendered_) {
        first_tunnel_frame_rendered_ = true;
        auto notify = notify_->dup();
        notify->setInt32(kWhat, kWhatFirstTunnelFrame);
        notify->setInt64("pts_us", pts_us);
        notify->post();
      }
      break;
    }

    default:
      AVPDecoderBase::onMessageReceived(msg);
      break;
  }
}

}  // namespace player
}  // namespace ave
