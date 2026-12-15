/*
 * avp_passthrough_decoder.cc
 * Copyright (C) 2025 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "avp_passthrough_decoder.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "base/logging.h"
#include "media/audio/audio.h"
#include "media/foundation/media_errors.h"
#include "media/foundation/media_frame.h"

#include "avp_audio_render.h"

#include "message_def.h"

using ave::media::MediaFrame;

namespace ave {
namespace player {

namespace {
// Maximum size of cached data before we stop fetching
const size_t kMaxCachedBytes = 200000;

// Aggregate small AAC access units into modest chunks so offload startup does
// not rely on hundreds of tiny writes.
const size_t kAggregateBufferSizeBytes = 4 * 1024;
const int64_t kAggregateBufferDurationUs = 200000;

// Maximum number of frames to keep in the render queue for passthrough audio.
// This provides back-pressure so the decoder doesn't flood the queue faster
// than real-time, which would cause queue overflow, oldest-frame drops, and
// a broken passthrough pacing anchor in the audio renderer.
const size_t kMaxPassthroughQueueFrames = 10;
}  // namespace

AVPPassthroughDecoder::AVPPassthroughDecoder(
    const std::shared_ptr<Message>& notify,
    const std::shared_ptr<ContentSource>& source,
    const std::shared_ptr<AVPRender>& render,
    bool aac_offload_adts_enabled)
    : AVPDecoderBase(notify, source, render),
      skip_rendering_until_media_time_us_(-1LL),
      reached_eos_(true),
      pending_buffers_to_drain_(0),
      total_bytes_(0),
      cached_bytes_(0),
      pending_audio_access_unit_(nullptr),
      pending_audio_err_(OK),
      audio_config_(media::DefaultAudioConfig),
      aac_offload_adts_enabled_(aac_offload_adts_enabled),
      buffer_generation_(0) {
  AVE_LOG(LS_VERBOSE) << "AVPPassthroughDecoder created";
}

AVPPassthroughDecoder::~AVPPassthroughDecoder() {
  AVE_LOG(LS_VERBOSE) << "~AVPPassthroughDecoder";
}

void AVPPassthroughDecoder::OnConfigure(
    const std::shared_ptr<MediaMeta>& format) {
  AVE_LOG(LS_VERBOSE) << "OnConfigure";

  cached_bytes_ = 0;
  pending_buffers_to_drain_ = 0;
  reached_eos_ = false;
  ++buffer_generation_;

  auto audio_render = std::static_pointer_cast<AVPAudioRender>(avp_render_);
  codec_private_data_ = format ? format->private_data() : nullptr;
  if (!audio_render->IsAudioSinkReady(&audio_config_)) {
    audio_config_ = AVPAudioRender::ConvertToAudioConfig(*format);
    audio_render->OpenAudioSink(audio_config_);
  }

  // Request input buffers to start the decoding process
  OnRequestInputBuffers();
}

void AVPPassthroughDecoder::OnSetParameters(
    const std::shared_ptr<Message>& params) {
  AVE_LOG(LS_VERBOSE) << "OnSetParameters: " << params->what();
  // TODO: Implement parameter setting for passthrough decoder
}

void AVPPassthroughDecoder::OnSetVideoRender(
    const std::shared_ptr<VideoRender>& /*video_render*/) {
  // Passthrough decoder doesn't need video render
  AVE_LOG(LS_VERBOSE) << "OnSetVideoRender: ignored for passthrough decoder";
}

void AVPPassthroughDecoder::OnStart() {
  AVE_LOG(LS_VERBOSE) << "OnStart";
  paused_ = false;
  OnRequestInputBuffers();
}

void AVPPassthroughDecoder::OnPause() {
  AVE_LOG(LS_VERBOSE) << "OnPause";
  paused_ = true;
  // Passthrough decoder doesn't need special pause handling
}

void AVPPassthroughDecoder::OnResume() {
  AVE_LOG(LS_VERBOSE) << "OnResume";
  paused_ = false;
  OnRequestInputBuffers();
}

void AVPPassthroughDecoder::OnFlush() {
  AVE_LOG(LS_VERBOSE) << "OnFlush";
  ++buffer_generation_;
  skip_rendering_until_media_time_us_ = -1;
  aggregate_buffer_.reset();
  pending_audio_access_unit_.reset();
  pending_audio_err_ = OK;
  pending_buffers_to_drain_ = 0;
  cached_bytes_ = 0;
  reached_eos_ = false;
}

void AVPPassthroughDecoder::OnShutdown() {
  OnFlush();
  reached_eos_ = true;
}

bool AVPPassthroughDecoder::IsStaleReply(const std::shared_ptr<Message>& msg) {
  int32_t generation{};
  AVE_CHECK(msg->findInt32("generation", &generation));
  return generation != buffer_generation_;
}

bool AVPPassthroughDecoder::IsDoneFetching() const {
  AVE_LOG(LS_VERBOSE) << "IsDoneFetching: cached_bytes=" << cached_bytes_
                      << ", reached_eos=" << reached_eos_
                      << ", paused=" << paused_;

  if (cached_bytes_ >= kMaxCachedBytes || reached_eos_ || paused_) {
    return true;
  }
  // Back-pressure: stop fetching when the render queue is near full.
  // This prevents queue overflow that would cause oldest audio frames to be
  // dropped, breaking the passthrough pacing anchor in the audio renderer.
  if (avp_render_ && avp_render_->QueueSize() >= kMaxPassthroughQueueFrames) {
    return true;
  }
  return false;
}

bool AVPPassthroughDecoder::DoRequestInputBuffers() {
  AVE_LOG(LS_VERBOSE) << "DoRequestInputBuffers: cached_bytes="
                      << cached_bytes_;
  status_t err = OK;
  while (!IsDoneFetching()) {
    std::shared_ptr<MediaFrame> packet;

    err = FetchInputData(packet);

    if (err != OK) {
      AVE_LOG(LS_VERBOSE)
          << "DoRequestInputBuffers: FetchInputData returned err=" << err;
      break;
    }

    OnInputBufferFilled(packet);
  }

  // GenericSource (local files) does not implement FeedMoreESData — it
  // refills its internal queue asynchronously via PostReadBuffer.  Always
  // retry when WOULD_BLOCK so the decoder polls until data arrives.
  if (err == WOULD_BLOCK) {
    source_->FeedMoreESData();  // hint for live/HLS sources; may be a no-op
    return true;
  }
  return false;
}

std::shared_ptr<MediaFrame> AVPPassthroughDecoder::AggregateBuffer(
    const std::shared_ptr<MediaFrame>& packet) {
  if (packet == nullptr) {
    auto aggregate = aggregate_buffer_;
    aggregate_buffer_ = nullptr;
    return aggregate;
  }

  const size_t packet_size = packet->size();
  auto* packet_audio_info = packet->audio_info();
  if (packet_size == 0 || packet_audio_info == nullptr) {
    return packet;
  }

  if (!packet_audio_info->has_adts_header ||
      packet_size >= kAggregateBufferSizeBytes) {
    if (!aggregate_buffer_ || aggregate_buffer_->size() == 0) {
      return packet;
    }
    pending_audio_err_ = OK;
    pending_audio_access_unit_ = packet;
    auto aggregate = aggregate_buffer_;
    aggregate_buffer_ = nullptr;
    return aggregate;
  }

  if (aggregate_buffer_ == nullptr) {
    aggregate_buffer_ =
        MediaFrame::CreateShared(kAggregateBufferSizeBytes, MediaType::AUDIO);
    aggregate_buffer_->setRange(0, 0);
    auto* aggregate_audio_info = aggregate_buffer_->audio_info();
    AVE_CHECK(aggregate_audio_info != nullptr);
    *aggregate_audio_info = *packet_audio_info;
    aggregate_audio_info->duration = base::TimeDelta::Zero();
    aggregate_audio_info->samples_per_channel = 0;
  }

  size_t aggregate_size = aggregate_buffer_->size();
  if (aggregate_size + packet_size > aggregate_buffer_->capacity()) {
    pending_audio_err_ = OK;
    pending_audio_access_unit_ = packet;
    auto aggregate = aggregate_buffer_;
    aggregate_buffer_ = nullptr;
    return aggregate;
  }

  memcpy(aggregate_buffer_->base() + aggregate_size, packet->data(),
         packet_size);
  aggregate_size += packet_size;
  aggregate_buffer_->setRange(0, aggregate_size);

  auto* aggregate_audio_info = aggregate_buffer_->audio_info();
  AVE_CHECK(aggregate_audio_info != nullptr);
  if (packet_audio_info->duration.IsFinite()) {
    if (!aggregate_audio_info->duration.IsFinite()) {
      aggregate_audio_info->duration = packet_audio_info->duration;
    } else {
      aggregate_audio_info->duration += packet_audio_info->duration;
    }
  }
  if (packet_audio_info->samples_per_channel > 0) {
    if (aggregate_audio_info->samples_per_channel < 0) {
      aggregate_audio_info->samples_per_channel = 0;
    }
    aggregate_audio_info->samples_per_channel +=
        packet_audio_info->samples_per_channel;
  }

  if (aggregate_size < kAggregateBufferSizeBytes &&
      (!aggregate_audio_info->duration.IsFinite() ||
       aggregate_audio_info->duration.us() < kAggregateBufferDurationUs) &&
      !packet_audio_info->eos) {
    return nullptr;
  }

  auto aggregate = aggregate_buffer_;
  aggregate_buffer_ = nullptr;
  return aggregate;
}

status_t AVPPassthroughDecoder::DequeueAccessUnit(
    std::shared_ptr<MediaFrame>& packet) {
  status_t err = OK;
  if (pending_audio_access_unit_ || pending_audio_err_ != OK) {
    packet = pending_audio_access_unit_;
    pending_audio_access_unit_ = nullptr;
    err = pending_audio_err_;
    pending_audio_err_ = OK;
    AVE_LOG(LS_VERBOSE) << "feedDecoderInputData() use mPendingAudioAccessUnit";
  } else {
    err = source_->DequeueAccessUnit(MediaType::AUDIO, packet);
  }

  if (err == media::INFO_DISCONTINUITY || err == media::ERROR_END_OF_STREAM) {
    if (aggregate_buffer_ != nullptr) {
      pending_audio_err_ = err;
      pending_audio_access_unit_ = packet;
      packet.reset();
      AVE_LOG(LS_VERBOSE) << "return aggregated buffer and save err(=" << err
                          << ") for later";
      err = OK;
    }
  }
  return err;
}

status_t AVPPassthroughDecoder::FetchInputData(
    std::shared_ptr<MediaFrame>& packet) {
  do {
    status_t err = DequeueAccessUnit(packet);

    if (err == WOULD_BLOCK) {
      AVE_LOG(LS_VERBOSE)
          << "FetchInputData: DequeueAccessUnit returned WOULD_BLOCK";
      return err;
    }
    if (err != OK) {
      AVE_LOG(LS_VERBOSE) << "FetchInputData: DequeueAccessUnit returned err="
                          << err;
      if (err == media::ERROR_END_OF_STREAM) {
        reached_eos_ = true;
        auto eos = MediaFrame::CreateShared(0, MediaType::AUDIO);
        eos->meta()->SetEos(true);
        auto done = notify_->dup();
        done->setInt32(kWhat, 'eos ');
        done->setInt32("is_audio", 1);
        avp_render_->RenderFrame(eos, [done](bool rendered) {
          if (rendered) {
            done->post();
          }
        });
        AVE_LOG(LS_INFO) << "Passthrough decoder: End of stream reached";
      } else {
        ReportError(err);
      }
      return err;
    }
  } while (!packet && pending_audio_err_ == OK);

  AVE_LOG(LS_VERBOSE) << "FetchInputData: got packet of size "
                      << packet->size();

  return OK;
}

std::shared_ptr<MediaFrame> AVPPassthroughDecoder::PreparePacketForOffload(
    const std::shared_ptr<MediaFrame>& packet,
    const media::audio_config_t& audio_config,
    const std::shared_ptr<base::Buffer>& codec_private_data,
    bool aac_offload_adts_enabled) {
  constexpr size_t kAdtsHeaderSize = 7;
  constexpr size_t kMaxAdtsPayloadSize = 8191 - kAdtsHeaderSize;
  if (!aac_offload_adts_enabled || !packet || packet->size() == 0 ||
      packet->size() > kMaxAdtsPayloadSize ||
      audio_config.format != media::AUDIO_FORMAT_AAC_LC ||
      audio_config.hw_av_sync || !codec_private_data ||
      codec_private_data->size() < 2) {
    return packet;
  }

  const auto* audio = packet->audio_info();
  if (!audio || audio->has_adts_header) {
    return packet;
  }

  const auto* asc = codec_private_data->data();
  const unsigned audio_object_type = asc[0] >> 3;
  const unsigned frequency_index = ((asc[0] & 7U) << 1) | (asc[1] >> 7);
  const unsigned channel_config = (asc[1] >> 3) & 15U;
  if (audio_object_type != 2 || frequency_index >= 13 || channel_config == 0 ||
      channel_config > 7 || (asc[1] & 7U) != 0) {
    return packet;
  }

  // Give every raw AAC-LC access unit a boundary before batching writes.
  const size_t size = packet->size() + kAdtsHeaderSize;
  auto framed = MediaFrame::CreateShared(size, media::MediaType::AUDIO);
  *framed->meta() = *packet->meta();
  framed->audio_info()->has_adts_header = true;
  auto* data = framed->data();
  data[0] = 0xff;
  data[1] = 0xf1;
  data[2] =
      static_cast<uint8_t>(((audio_object_type - 1) << 6) |
                           (frequency_index << 2) | (channel_config >> 2));
  data[3] = static_cast<uint8_t>(((channel_config & 3) << 6) | (size >> 11));
  data[4] = static_cast<uint8_t>(size >> 3);
  data[5] = static_cast<uint8_t>(((size & 7) << 5) | 0x1f);
  data[6] = 0xfc;
  std::memcpy(data + kAdtsHeaderSize, packet->data(), packet->size());
  return framed;
}

void AVPPassthroughDecoder::OnInputBufferFilled(
    const std::shared_ptr<MediaFrame>& packet) {
  auto prepared_packet = PreparePacketForOffload(
      packet, audio_config_, codec_private_data_, aac_offload_adts_enabled_);
  if (audio_config_.format == media::AUDIO_FORMAT_AAC_LC &&
      !audio_config_.hw_av_sync) {
    prepared_packet = AggregateBuffer(prepared_packet);
    if (!prepared_packet) {
      return;
    }
  }

  total_bytes_ += prepared_packet->size();
  AVE_LOG(LS_VERBOSE) << "OnInputBufferFilled: totalBytes=" << total_bytes_;
  if (reached_eos_) {
    return;
  }

  cached_bytes_ += prepared_packet->size();

  auto consumed =
      std::make_shared<Message>(kWhatBufferConsumed, shared_from_this());
  consumed->setInt32("generation", buffer_generation_);
  consumed->setInt32("size", static_cast<int32_t>(prepared_packet->size()));
  avp_render_->RenderFrame(prepared_packet,
                           [consumed](bool) { consumed->post(); });

  pending_buffers_to_drain_++;
  AVE_LOG(LS_VERBOSE) << "OnInputBufferFilled: #ToDrain="
                      << pending_buffers_to_drain_
                      << ", cachedBytes=" << cached_bytes_;
}

void AVPPassthroughDecoder::OnBufferConsumed(int32_t size) {
  --pending_buffers_to_drain_;
  cached_bytes_ -= size;
  AVE_LOG(LS_VERBOSE) << "OnBufferConsumed: #ToDrain="
                      << pending_buffers_to_drain_ << ", consumed: " << size
                      << ", cachedBytes=" << cached_bytes_;
  OnRequestInputBuffers();
}

void AVPPassthroughDecoder::onMessageReceived(
    const std::shared_ptr<Message>& msg) {
  switch (msg->what()) {
    case kWhatBufferConsumed: {
      if (!IsStaleReply(msg)) {
        int32_t size{};
        AVE_CHECK(msg->findInt32("size", &size));
        OnBufferConsumed(size);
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
