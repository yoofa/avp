/*
 * avp_passthrough_decoder_unittest.cc
 * Copyright (C) 2025 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "avp_passthrough_decoder.h"

#include <array>
#include <cstring>
#include <vector>

#include "test/gtest.h"

namespace ave {
namespace player {

namespace {

std::shared_ptr<media::MediaFrame> CreateTestAACPacket(
    const std::vector<uint8_t>& data) {
  auto packet =
      media::MediaFrame::CreateShared(data.size(), media::MediaType::AUDIO);
  auto* audio_info = packet->audio_info();
  audio_info->codec_id = media::CodecId::AVE_CODEC_ID_AAC;
  audio_info->sample_rate_hz = 44100;
  audio_info->channel_layout = media::CHANNEL_LAYOUT_STEREO;
  audio_info->bits_per_sample = 16;
  audio_info->pts = base::Timestamp::Micros(1000);
  audio_info->duration = base::TimeDelta::Micros(23220);
  std::memcpy(packet->data(), data.data(), data.size());
  packet->setRange(0, data.size());
  return packet;
}

media::audio_config_t CreateAacOffloadConfig() {
  media::audio_config_t config = media::DefaultAudioConfig;
  config.sample_rate = 44100;
  config.channel_layout = media::CHANNEL_LAYOUT_STEREO;
  config.format = media::AUDIO_FORMAT_AAC_LC;
  config.offload_info.format = media::AUDIO_FORMAT_AAC_LC;
  return config;
}

}  // namespace

class AVPPassthroughDecoderTest : public ::testing::Test {};

TEST_F(AVPPassthroughDecoderTest, PassesRawAacOffloadPacketUnchanged) {
  const std::vector<uint8_t> payload = {0x11, 0x22, 0x33, 0x44};

  auto prepared = AVPPassthroughDecoder::PreparePacketForOffload(
      CreateTestAACPacket(payload), CreateAacOffloadConfig(), nullptr, false);

  ASSERT_NE(prepared, nullptr);
  EXPECT_EQ(prepared->size(), payload.size());
  EXPECT_TRUE(std::equal(payload.begin(), payload.end(), prepared->data()));
}

TEST_F(AVPPassthroughDecoderTest, FramesRawAacLcBeforeOffload) {
  // AudioSpecificConfig from the MP4 sample: AAC-LC, 32 kHz, mono.
  const std::array<uint8_t, 2> asc_bytes{0x12, 0x88};
  const auto asc =
      std::make_shared<base::Buffer>(asc_bytes.data(), asc_bytes.size());
  const std::vector<uint8_t> payload(4096, 0x11);
  const auto packet = CreateTestAACPacket(payload);
  const auto config = CreateAacOffloadConfig();
  const auto framed =
      AVPPassthroughDecoder::PreparePacketForOffload(packet, config, asc, true);
  const std::array<uint8_t, 7> header{0xff, 0xf1, 0x54, 0x42, 0x00, 0xff, 0xfc};
  ASSERT_EQ(framed->size(), payload.size() + header.size());
  EXPECT_TRUE(framed->audio_info()->has_adts_header);
  EXPECT_EQ(AVPPassthroughDecoder::PreparePacketForOffload(packet, config, asc,
                                                           false),
            packet);
  EXPECT_TRUE(std::equal(header.begin(), header.end(), framed->data()));
  EXPECT_TRUE(std::equal(payload.begin(), payload.end(),
                         framed->data() + header.size()));
  EXPECT_EQ(framed->meta()->pts(), packet->meta()->pts());
  EXPECT_EQ(framed->meta()->duration(), packet->meta()->duration());
  EXPECT_EQ(
      AVPPassthroughDecoder::PreparePacketForOffload(framed, config, asc, true),
      framed);
}

TEST_F(AVPPassthroughDecoderTest, DoesNotDoubleWrapAdtsAacOffloadPacket) {
  const std::vector<uint8_t> adts_packet = {0xFF, 0xF1, 0x50, 0x80, 0x01, 0x7F,
                                            0xFC, 0x11, 0x22, 0x33, 0x44};

  const std::array<uint8_t, 2> asc_bytes{0x12, 0x10};
  const auto asc =
      std::make_shared<base::Buffer>(asc_bytes.data(), asc_bytes.size());
  auto packet = CreateTestAACPacket(adts_packet);
  packet->audio_info()->has_adts_header = true;
  auto prepared = AVPPassthroughDecoder::PreparePacketForOffload(
      packet, CreateAacOffloadConfig(), asc, true);
  EXPECT_EQ(prepared, packet);

  ASSERT_NE(prepared, nullptr);
  EXPECT_EQ(prepared->size(), adts_packet.size());
  EXPECT_TRUE(
      std::equal(adts_packet.begin(), adts_packet.end(), prepared->data()));
}

}  // namespace player
}  // namespace ave
