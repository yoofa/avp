/*
 * avp_audio_render_unittest.cc
 * Copyright (C) 2025 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "avp_audio_render.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <vector>

#include "base/logging.h"
#include "base/time_utils.h"
#include "media/audio/audio_device.h"
#include "media/foundation/media_frame.h"

#include "mock_task_runner_factory.h"

#include "test/gtest.h"

namespace ave {
namespace player {

namespace {

class ScopedAudioTestClock : public base::ClockInterface {
 public:
  ScopedAudioTestClock() : previous_clock_(base::SetClockForTesting(this)) {}
  ~ScopedAudioTestClock() override {
    base::SetClockForTesting(previous_clock_);
  }
  int64_t TimeNanos() const override { return time_ns; }

  int64_t time_ns = 1000000000;

 private:
  base::ClockInterface* const previous_clock_;
};

// Mock AudioTrack for testing
class MockAudioTrack : public media::AudioTrack {
 public:
  MockAudioTrack() : ready_(false), started_(false) {}
  ~MockAudioTrack() override = default;

  bool ready() const override { return ready_; }
  ssize_t bufferSize() const override { return 8192; }
  ssize_t frameCount() const override { return 512; }
  ssize_t channelCount() const override { return 2; }
  ssize_t frameSize() const override { return 4; }
  uint32_t sampleRate() const override { return 44100; }
  uint32_t latency() const override { return 100; }
  float msecsPerFrame() const override { return 11.6f; }

  status_t GetTimestamp(media::AudioTimestamp* ts) const override {
    if (!ts) {
      return -EINVAL;
    }
    if (timestamp_.timeNs == 0) {
      return INVALID_OPERATION;
    }
    *ts = timestamp_;
    return OK;
  }

  int64_t GetBufferDurationInUs() const override { return buffer_duration_us_; }

  status_t Open(media::audio_config_t config,
                AudioCallback cb,
                void* cookie) override {
    config_ = config;
    callback_ = cb;
    cookie_ = cookie;
    ready_ = true;
    return OK;
  }

  ssize_t Write(const void* buffer,
                size_t size,
                bool /*blocking*/,
                std::optional<int64_t> pts_ns) override {
    if (pts_ns) {
      written_pts_ns_.push_back(*pts_ns);
    }
    if (!ready_) {
      return -1;
    }

    if (before_write_) {
      before_write_();
    }
    if (flush_count_ > 0 && require_start_after_flush_ && !started_) {
      return 0;
    }
    if (next_write_limit_) {
      size = std::min(size, *next_write_limit_);
      next_write_limit_.reset();
    }
    const auto* bytes = static_cast<const uint8_t*>(buffer);
    last_write_data_.assign(bytes, bytes + size);
    bytes_written_ += size;
    frames_written_ += size / frameSize();
    return static_cast<ssize_t>(size);
  }

  const std::vector<int64_t>& written_pts_ns() const { return written_pts_ns_; }

  status_t Start() override {
    if (!ready_) {
      return -1;
    }
    started_ = true;
    start_time_us_ = base::TimeMicros();
    return OK;
  }

  void Stop() override {
    started_ = false;
    ++stop_count_;
  }
  void Flush() override {
    bytes_written_ = 0;
    ++flush_count_;
  }
  void Pause() override { started_ = false; }
  void Close() override { ready_ = false; }

  // Test helper methods
  media::audio_config_t GetConfig() const { return config_; }
  size_t GetBytesWritten() const { return bytes_written_; }
  void LimitNextWrite(size_t size) { next_write_limit_ = size; }
  bool IsStarted() const { return started_; }
  int FlushCount() const { return flush_count_; }
  int StopCount() const { return stop_count_; }
  void RequireStartAfterFlush() { require_start_after_flush_ = true; }
  void SetBeforeWrite(std::function<void()> callback) {
    before_write_ = std::move(callback);
  }
  const std::vector<uint8_t>& GetLastWriteData() const {
    return last_write_data_;
  }
  void SetPosition(int64_t position,
                   media::AudioTimestampQuality quality =
                       media::AudioTimestampQuality::ESTIMATED) {
    timestamp_ = {.framePosition = position,
                  .timeNs = base::TimeMicros() * 1000,
                  .quality = quality};
  }
  void SetFramesWritten(uint32_t frames_written) {
    frames_written_ = frames_written;
  }
  void SetBufferDurationInUs(int64_t buffer_duration_us) {
    buffer_duration_us_ = buffer_duration_us;
  }

 private:
  bool ready_;
  bool started_;
  media::audio_config_t config_;
  AudioCallback callback_;
  void* cookie_{};
  media::AudioTimestamp timestamp_;
  uint32_t frames_written_ = 0;
  size_t bytes_written_ = 0;
  std::optional<size_t> next_write_limit_;
  std::function<void()> before_write_;
  bool require_start_after_flush_ = false;
  int flush_count_ = 0;
  int stop_count_ = 0;
  int64_t start_time_us_ = 0;
  int64_t buffer_duration_us_ = 100000;
  std::vector<uint8_t> last_write_data_;
  std::vector<int64_t> written_pts_ns_;
};

// Mock AudioDevice for testing
class MockAudioDevice : public media::AudioDevice {
 public:
  MockAudioDevice() = default;
  ~MockAudioDevice() override = default;

  status_t Init() override { return OK; }

  std::shared_ptr<media::AudioTrack> CreateAudioTrack() override {
    last_track_ = std::make_shared<MockAudioTrack>();
    return last_track_;
  }

  std::shared_ptr<media::AudioRecord> CreateAudioRecord() override {
    return nullptr;
  }

  std::shared_ptr<media::AudioLoopback> CreateAudioLoopback() override {
    return nullptr;
  }

  std::vector<std::pair<int, media::AudioDeviceInfo>> GetSupportedAudioDevices()
      override {
    return {};
  }

  status_t SetAudioInputDevice(int /*device_id*/) override { return OK; }
  status_t SetAudioOutputDevice(int /*device_id*/) override { return OK; }

  std::shared_ptr<MockAudioTrack> last_track() const { return last_track_; }

 private:
  std::shared_ptr<MockAudioTrack> last_track_;
};

// Mock AVSyncController for testing
class MockAVSyncController : public IAVSyncController {
 public:
  MockAVSyncController()
      : current_time_us_(0), playback_rate_(1.0f), paused_(false) {}

  void UpdateAnchor(int64_t media_pts_us,
                    int64_t sys_time_us,
                    int64_t max_media_time_us) override {
    anchor_media_pts_us_ = media_pts_us;
    anchor_sys_time_us_ = sys_time_us;
    max_media_time_us_ = max_media_time_us;
    update_count_++;
  }

  int64_t GetMasterClock(int64_t) const override { return current_time_us_; }
  void SetPlaybackRate(float rate) override { playback_rate_ = rate; }
  float GetPlaybackRate() const override { return playback_rate_; }
  void SetClockType(ClockType type) override { clock_type_ = type; }
  ClockType GetClockType() const override { return clock_type_; }
  void Pause() override { paused_ = true; }
  void Resume() override { paused_ = false; }
  void Reset() override { current_time_us_ = 0; }

  // Test helper methods
  void SetCurrentTime(int64_t time_us) { current_time_us_ = time_us; }
  int64_t GetAnchorMediaPts() const { return anchor_media_pts_us_; }
  int64_t GetAnchorSysTime() const { return anchor_sys_time_us_; }
  int64_t GetMaxMediaTime() const { return max_media_time_us_; }
  int GetUpdateCount() const { return update_count_; }

 private:
  int64_t current_time_us_;
  float playback_rate_;
  bool paused_;
  ClockType clock_type_ = ClockType::kAudio;
  int64_t anchor_media_pts_us_ = 0;
  int64_t anchor_sys_time_us_ = 0;
  int64_t max_media_time_us_ = 0;
  int update_count_ = 0;
};

// Helper function to create a test audio frame
std::shared_ptr<media::MediaFrame> CreateTestAudioFrame(
    int64_t pts_us,
    size_t data_size = 1024) {
  auto frame = media::MediaFrame::Create(data_size);

  auto* audio_info = frame.audio_info();
  if (audio_info) {
    audio_info->codec_id = media::CodecId::AVE_CODEC_ID_PCM_S16LE;
    audio_info->sample_rate_hz = 44100;
    audio_info->channel_layout = media::CHANNEL_LAYOUT_STEREO;
    audio_info->bits_per_sample = 16;
    audio_info->pts = base::Timestamp::Micros(pts_us);
    audio_info->duration =
        base::TimeDelta::Micros(23220);  // ~1 frame at 44.1kHz
  }

  // Fill with dummy audio data
  auto* data = const_cast<uint8_t*>(frame.data());
  for (size_t i = 0; i < data_size; i++) {
    data[i] = static_cast<uint8_t>(i % 256);
  }

  return std::make_shared<media::MediaFrame>(frame);
}

std::shared_ptr<media::MediaFrame> CreateTestAACFrame(
    int64_t pts_us,
    std::vector<uint8_t> data) {
  auto frame =
      media::MediaFrame::CreateShared(data.size(), media::MediaType::AUDIO);
  auto* audio_info = frame->audio_info();
  if (audio_info) {
    audio_info->codec_id = media::CodecId::AVE_CODEC_ID_AAC;
    audio_info->sample_rate_hz = 44100;
    audio_info->channel_layout = media::CHANNEL_LAYOUT_STEREO;
    audio_info->bits_per_sample = 16;
    audio_info->pts = base::Timestamp::Micros(pts_us);
    audio_info->duration = base::TimeDelta::Micros(23220);
  }

  std::memcpy(frame->data(), data.data(), data.size());
  frame->setRange(0, data.size());
  return frame;
}

}  // namespace

class AVPAudioRenderTest : public ::testing::Test {
 protected:
  void SetUp() override {
    mock_task_runner_factory_ = std::make_unique<MockTaskRunnerFactory>();
    mock_audio_device_ = std::make_shared<MockAudioDevice>();
    mock_avsync_controller_ = std::make_unique<MockAVSyncController>();

    audio_render_ = std::make_unique<AVPAudioRender>(
        mock_task_runner_factory_.get(), mock_avsync_controller_.get(),
        mock_audio_device_,
        true);  // master stream
  }

  void TearDown() override {
    audio_render_.reset();
    mock_avsync_controller_.reset();
    mock_audio_device_.reset();
    mock_task_runner_factory_.reset();
  }

  std::unique_ptr<MockTaskRunnerFactory> mock_task_runner_factory_;
  std::shared_ptr<MockAudioDevice> mock_audio_device_;
  std::unique_ptr<MockAVSyncController> mock_avsync_controller_;
  std::unique_ptr<AVPAudioRender> audio_render_;
};

TEST_F(AVPAudioRenderTest, Construction) {
  EXPECT_NE(audio_render_, nullptr);
  EXPECT_FALSE(audio_render_->IsAudioSinkReady());
}

TEST_F(AVPAudioRenderTest, OpenAudioSink) {
  media::audio_config_t config = media::DefaultAudioConfig;
  config.sample_rate = 44100;
  config.channel_layout = media::CHANNEL_LAYOUT_STEREO;
  config.format = media::AUDIO_FORMAT_PCM_16_BIT;

  status_t result = audio_render_->OpenAudioSink(config);
  EXPECT_EQ(result, OK);
  EXPECT_TRUE(audio_render_->IsAudioSinkReady());
}

TEST_F(AVPAudioRenderTest, CloseAudioSink) {
  media::audio_config_t config = media::DefaultAudioConfig;
  audio_render_->OpenAudioSink(config);
  EXPECT_TRUE(audio_render_->IsAudioSinkReady());

  audio_render_->CloseAudioSink();
  EXPECT_FALSE(audio_render_->IsAudioSinkReady());
}

TEST_F(AVPAudioRenderTest, SetPlaybackRate) {
  EXPECT_EQ(audio_render_->GetPlaybackRate(), 1.0f);

  audio_render_->SetPlaybackRate(2.0f);
  EXPECT_EQ(audio_render_->GetPlaybackRate(), 2.0f);

  // Test invalid rate
  audio_render_->SetPlaybackRate(0.0f);
  EXPECT_EQ(audio_render_->GetPlaybackRate(), 2.0f);  // Should not change
}

TEST_F(AVPAudioRenderTest, StartStopAudioTrack) {
  media::audio_config_t config = media::DefaultAudioConfig;
  audio_render_->OpenAudioSink(config);

  audio_render_->Start();
  // Note: We can't easily test if the audio track was started without exposing
  // the internal audio track, but we can test that Start() doesn't crash

  audio_render_->Stop();
  // Similarly, we can test that Stop() doesn't crash
}

TEST_F(AVPAudioRenderTest,
       OpenCompressedAudioSinkDefersTrackStartWhenRendererAlreadyRunning) {
  media::audio_config_t config = media::DefaultAudioConfig;
  config.sample_rate = 44100;
  config.channel_layout = media::CHANNEL_LAYOUT_STEREO;
  config.format = media::AUDIO_FORMAT_AAC_LC;

  audio_render_->Start();

  ASSERT_EQ(audio_render_->OpenAudioSink(config), OK);
  auto track = mock_audio_device_->last_track();
  ASSERT_NE(track, nullptr);
  EXPECT_FALSE(track->IsStarted());
}

TEST_F(AVPAudioRenderTest, RenderAudioFrame) {
  media::audio_config_t config = media::DefaultAudioConfig;
  audio_render_->OpenAudioSink(config);
  audio_render_->Start();

  auto frame =
      CreateTestAudioFrame(1000);  // Use smaller PTS (1ms instead of 1s)
  audio_render_->RenderFrame(frame);

  // For audio frames, they are scheduled immediately (delay=0)
  // So we only need to advance time once and run tasks
  mock_task_runner_factory_->runner()->AdvanceTimeUs(1000);
  mock_task_runner_factory_->runner()->RunDueTasks();

  ASSERT_NE(mock_audio_device_->last_track(), nullptr);
  EXPECT_GT(mock_audio_device_->last_track()->GetBytesWritten(), 0u);
  EXPECT_EQ(mock_avsync_controller_->GetUpdateCount(), 0);

  mock_audio_device_->last_track()->SetPosition(0);
  audio_render_->RenderFrame(CreateTestAudioFrame(24220));
  mock_task_runner_factory_->runner()->AdvanceTimeUs(30000);
  mock_task_runner_factory_->runner()->RunDueTasks();
  EXPECT_EQ(mock_avsync_controller_->GetUpdateCount(), 0);

  mock_audio_device_->last_track()->SetPosition(1);
  audio_render_->RenderFrame(CreateTestAudioFrame(47440));
  mock_task_runner_factory_->runner()->AdvanceTimeUs(60000);
  mock_task_runner_factory_->runner()->RunDueTasks();
  EXPECT_GT(mock_avsync_controller_->GetUpdateCount(), 0);
}

TEST_F(AVPAudioRenderTest, PcmAnchorUsesReportedBufferDurationAfterTimeout) {
  ScopedAudioTestClock clock;
  media::audio_config_t config = media::DefaultAudioConfig;
  config.sample_rate = 44100;
  config.channel_layout = media::CHANNEL_LAYOUT_STEREO;
  config.format = media::AUDIO_FORMAT_PCM_16_BIT;
  ASSERT_EQ(audio_render_->OpenAudioSink(config), OK);
  audio_render_->Start();

  auto track = mock_audio_device_->last_track();
  ASSERT_NE(track, nullptr);
  track->SetBufferDurationInUs(100000);

  audio_render_->RenderFrame(CreateTestAudioFrame(1'000'000));
  mock_task_runner_factory_->runner()->AdvanceTimeUs(1000);
  mock_task_runner_factory_->runner()->RunDueTasks();

  EXPECT_EQ(mock_avsync_controller_->GetUpdateCount(), 0);

  clock.time_ns += 1'500'000'000;
  audio_render_->RenderFrame(CreateTestAudioFrame(1'023'220));
  mock_task_runner_factory_->runner()->AdvanceTimeUs(30000);
  mock_task_runner_factory_->runner()->RunDueTasks();

  EXPECT_EQ(mock_avsync_controller_->GetAnchorMediaPts(), 946'440);
}

TEST_F(AVPAudioRenderTest, SeekFlushDiscardsPartiallyWrittenPcm) {
  ScopedAudioTestClock clock;
  media::audio_config_t config = media::DefaultAudioConfig;
  config.sample_rate = 44100;
  config.channel_layout = media::CHANNEL_LAYOUT_STEREO;
  config.format = media::AUDIO_FORMAT_PCM_16_BIT;
  ASSERT_EQ(audio_render_->OpenAudioSink(config), OK);
  audio_render_->Start();

  auto track = mock_audio_device_->last_track();
  auto* runner = mock_task_runner_factory_->runner();
  track->LimitNextWrite(512);
  audio_render_->RenderFrame(CreateTestAudioFrame(1'000'000));
  runner->AdvanceTimeUs(1000);
  runner->RunDueTasks();
  ASSERT_EQ(track->GetBytesWritten(), 512u);

  audio_render_->Pause();
  audio_render_->SuspendForSeek();
  audio_render_->StartPaused();
  const int64_t seek_pts_us = 18'880'000;
  track->SetPosition(0, media::AudioTimestampQuality::PRECISE);
  audio_render_->RenderFrame(CreateTestAudioFrame(seek_pts_us));
  runner->AdvanceTimeUs(1000);
  runner->RunDueTasks();

  EXPECT_EQ(track->GetBytesWritten(), 0u);
  EXPECT_FALSE(track->IsStarted());
  audio_render_->Resume();
  runner->RunDueTasks();

  EXPECT_EQ(track->GetBytesWritten(), 1024u);
  EXPECT_EQ(mock_avsync_controller_->GetAnchorMediaPts(), seek_pts_us);
}

TEST_F(AVPAudioRenderTest, TunnelAudioRetriesWithTheOriginalPresentationTime) {
  ScopedAudioTestClock clock;
  auto config = media::DefaultAudioConfig;
  config.hw_av_sync = true;
  config.audio_session_id = 42;
  ASSERT_EQ(audio_render_->OpenAudioSink(config), OK);
  audio_render_->Start();

  auto track = mock_audio_device_->last_track();
  auto* runner = mock_task_runner_factory_->runner();
  track->LimitNextWrite(512);
  audio_render_->RenderFrame(CreateTestAudioFrame(1'000'000));
  runner->RunDueTasks();
  ASSERT_EQ(track->GetBytesWritten(), 512u);
  audio_render_->RenderFrame(CreateTestAudioFrame(1'023'220));
  runner->AdvanceTimeUs(20'000);
  runner->RunDueTasks();

  ASSERT_GE(track->written_pts_ns().size(), 2u);
  EXPECT_EQ(track->written_pts_ns()[0], 1'000'000'000);
  EXPECT_EQ(track->written_pts_ns()[1], 1'000'000'000);
}

TEST_F(AVPAudioRenderTest, TunnelEac3WritesCompressedAccessUnitWithTimestamp) {
  auto config = media::DefaultAudioConfig;
  config.format = media::AUDIO_FORMAT_E_AC3;
  config.channel_layout = media::CHANNEL_LAYOUT_5_1;
  config.hw_av_sync = true;
  config.audio_session_id = 42;
  ASSERT_EQ(audio_render_->OpenAudioSink(config), OK);
  auto track = mock_audio_device_->last_track();
  audio_render_->Start();

  auto frame = CreateTestAACFrame(123'456, {1, 2, 3, 4});
  frame->audio_info()->codec_id = media::CodecId::AVE_CODEC_ID_EAC3;
  frame->audio_info()->channel_layout = config.channel_layout;
  audio_render_->RenderFrame(frame);
  mock_task_runner_factory_->runner()->RunDueTasks();

  EXPECT_EQ(mock_audio_device_->last_track(), track);
  EXPECT_EQ(track->GetBytesWritten(), 4u);
  EXPECT_EQ(track->written_pts_ns(), std::vector<int64_t>{123'456'000});
}

TEST_F(AVPAudioRenderTest,
       ReopeningAudioSinkPreservesSessionAndUsesNewWriteMode) {
  auto config = media::DefaultAudioConfig;
  config.hw_av_sync = true;
  config.audio_session_id = 42;
  ASSERT_EQ(audio_render_->OpenAudioSink(config), OK);
  auto tunnel_track = mock_audio_device_->last_track();

  audio_render_->CloseAudioSink();
  config.hw_av_sync = false;
  config.audio_session_id = 0;
  ASSERT_EQ(audio_render_->OpenAudioSink(config), OK);
  EXPECT_FALSE(tunnel_track->ready());
  auto pcm_track = mock_audio_device_->last_track();
  EXPECT_EQ(pcm_track->GetConfig().audio_session_id, 42);
  EXPECT_FALSE(pcm_track->GetConfig().hw_av_sync);
  audio_render_->Start();
  audio_render_->RenderFrame(CreateTestAudioFrame(1'000'000));
  mock_task_runner_factory_->runner()->RunDueTasks();
  EXPECT_EQ(pcm_track->GetBytesWritten(), 1024u);
  EXPECT_TRUE(pcm_track->written_pts_ns().empty());
}

TEST_F(AVPAudioRenderTest, SeekWaitsForInFlightAudioWrite) {
  using namespace std::chrono_literals;

  media::audio_config_t config = media::DefaultAudioConfig;
  config.sample_rate = 44100;
  config.channel_layout = media::CHANNEL_LAYOUT_STEREO;
  config.format = media::AUDIO_FORMAT_PCM_16_BIT;
  ASSERT_EQ(audio_render_->OpenAudioSink(config), OK);
  audio_render_->Start();

  auto track = mock_audio_device_->last_track();
  auto* runner = mock_task_runner_factory_->runner();
  std::promise<void> write_entered;
  std::promise<void> finish_write;
  auto write_can_finish = finish_write.get_future();
  track->SetBeforeWrite([&] {
    write_entered.set_value();
    write_can_finish.wait();
  });
  bool rendered = false;
  audio_render_->RenderFrame(CreateTestAudioFrame(1'000'000),
                             [&](bool submitted) { rendered = submitted; });
  auto render = std::async(std::launch::async, [&] { runner->RunDueTasks(); });
  EXPECT_EQ(write_entered.get_future().wait_for(1s), std::future_status::ready);

  std::promise<void> seek_entered;
  auto seek = std::async(std::launch::async, [&] {
    seek_entered.set_value();
    audio_render_->Pause();
    audio_render_->SuspendForSeek();
  });
  EXPECT_EQ(seek_entered.get_future().wait_for(1s), std::future_status::ready);
  EXPECT_EQ(seek.wait_for(20ms), std::future_status::timeout);

  finish_write.set_value();
  render.get();
  seek.get();
  track->SetBeforeWrite({});
  EXPECT_TRUE(rendered);
  EXPECT_EQ(audio_render_->QueueSize(), 0u);
  EXPECT_EQ(track->GetBytesWritten(), 0u);
}

TEST_F(AVPAudioRenderTest, SeekRestartsOffloadSinkOnceOnResume) {
  ScopedAudioTestClock clock;
  media::audio_config_t config = media::DefaultAudioConfig;
  config.sample_rate = 44100;
  config.channel_layout = media::CHANNEL_LAYOUT_STEREO;
  config.format = media::AUDIO_FORMAT_AAC_LC;
  config.offload_info.format = media::AUDIO_FORMAT_AAC_LC;
  ASSERT_EQ(audio_render_->OpenAudioSink(config), OK);
  audio_render_->Start();

  auto track = mock_audio_device_->last_track();
  auto* runner = mock_task_runner_factory_->runner();
  track->RequireStartAfterFlush();
  track->LimitNextWrite(2);
  audio_render_->RenderFrame(CreateTestAACFrame(1'000'000, {1, 2, 3, 4}));
  runner->RunDueTasks();
  ASSERT_TRUE(track->IsStarted());

  audio_render_->Pause();
  audio_render_->SuspendForSeek();
  audio_render_->StartPaused();
  EXPECT_EQ(track->FlushCount(), 1);
  EXPECT_EQ(track->StopCount(), 0);
  EXPECT_FALSE(track->IsStarted());
  const int64_t seek_pts_us = 9'078'000;
  audio_render_->RenderFrame(CreateTestAACFrame(seek_pts_us, {5, 6, 7, 8}));
  runner->RunDueTasks();
  EXPECT_EQ(track->GetBytesWritten(), 0u);

  track->SetPosition(1, media::AudioTimestampQuality::PRECISE);
  audio_render_->Resume();
  runner->RunDueTasks();
  EXPECT_TRUE(track->IsStarted());
  EXPECT_EQ(track->GetBytesWritten(), 4u);
  EXPECT_GE(mock_avsync_controller_->GetAnchorMediaPts(), seek_pts_us);
}

TEST_F(AVPAudioRenderTest, NonMasterStream) {
  // Create a non-master stream renderer
  auto non_master_render = std::make_unique<AVPAudioRender>(
      mock_task_runner_factory_.get(), mock_avsync_controller_.get(),
      mock_audio_device_,
      false);  // not master stream

  media::audio_config_t config = media::DefaultAudioConfig;
  non_master_render->OpenAudioSink(config);
  non_master_render->Start();

  auto frame = CreateTestAudioFrame(1000);
  non_master_render->RenderFrame(frame);

  // For audio frames, they are scheduled immediately (delay=0)
  mock_task_runner_factory_->runner()->AdvanceTimeUs(1000);
  mock_task_runner_factory_->runner()->RunDueTasks();

  // Check that the sync controller was NOT updated (since this is not a master
  // stream)
  EXPECT_EQ(mock_avsync_controller_->GetUpdateCount(), 0);
}

TEST_F(AVPAudioRenderTest, FormatChangeDetection) {
  media::audio_config_t config = media::DefaultAudioConfig;
  audio_render_->OpenAudioSink(config);
  audio_render_->Start();

  // First frame with PCM format
  auto frame1 = CreateTestAudioFrame(1000);  // Use smaller PTS
  audio_render_->RenderFrame(frame1);
  mock_task_runner_factory_->runner()->AdvanceTimeUs(1000);
  mock_task_runner_factory_->runner()->RunDueTasks();

  // Second frame with different format (this would require a real format
  // change) For now, we just test that the renderer handles multiple frames
  auto frame2 = CreateTestAudioFrame(2000);  // Use smaller PTS
  audio_render_->RenderFrame(frame2);
  mock_task_runner_factory_->runner()->AdvanceTimeUs(1000);
  mock_task_runner_factory_->runner()->RunDueTasks();

  ASSERT_NE(mock_audio_device_->last_track(), nullptr);
  EXPECT_EQ(mock_audio_device_->last_track()->GetBytesWritten(),
            frame1->size() + frame2->size());
  EXPECT_EQ(mock_avsync_controller_->GetUpdateCount(), 0);
}

TEST_F(AVPAudioRenderTest, WritesRawAacOffloadFrameUnchanged) {
  media::audio_config_t config = media::DefaultAudioConfig;
  config.sample_rate = 44100;
  config.channel_layout = media::CHANNEL_LAYOUT_STEREO;
  config.format = media::AUDIO_FORMAT_AAC_LC;
  config.offload_info.format = media::AUDIO_FORMAT_AAC_LC;
  ASSERT_EQ(audio_render_->OpenAudioSink(config), OK);
  audio_render_->Start();

  auto track = mock_audio_device_->last_track();
  ASSERT_NE(track, nullptr);

  const std::vector<uint8_t> payload = {0x11, 0x22, 0x33, 0x44};
  audio_render_->RenderFrame(CreateTestAACFrame(1000, payload));
  mock_task_runner_factory_->runner()->AdvanceTimeUs(1000);
  mock_task_runner_factory_->runner()->RunDueTasks();

  const auto& written = track->GetLastWriteData();
  EXPECT_EQ(written, payload);
}

TEST_F(AVPAudioRenderTest, DoesNotDoubleWrapAdtsAacOffload) {
  media::audio_config_t config = media::DefaultAudioConfig;
  config.sample_rate = 44100;
  config.channel_layout = media::CHANNEL_LAYOUT_STEREO;
  config.format = media::AUDIO_FORMAT_AAC_LC;
  config.offload_info.format = media::AUDIO_FORMAT_AAC_LC;
  ASSERT_EQ(audio_render_->OpenAudioSink(config), OK);
  audio_render_->Start();

  auto track = mock_audio_device_->last_track();
  ASSERT_NE(track, nullptr);

  const std::vector<uint8_t> adts_frame = {0xFF, 0xF1, 0x50, 0x80, 0x01, 0x7F,
                                           0xFC, 0x11, 0x22, 0x33, 0x44};
  audio_render_->RenderFrame(CreateTestAACFrame(1000, adts_frame));
  mock_task_runner_factory_->runner()->AdvanceTimeUs(1000);
  mock_task_runner_factory_->runner()->RunDueTasks();

  EXPECT_EQ(track->GetLastWriteData(), adts_frame);
}

TEST_F(AVPAudioRenderTest, CompressedAnchorClampsToLastWrittenFrame) {
  media::audio_config_t config = media::DefaultAudioConfig;
  config.sample_rate = 44100;
  config.channel_layout = media::CHANNEL_LAYOUT_STEREO;
  config.format = media::AUDIO_FORMAT_AAC_LC;
  config.offload_info.format = media::AUDIO_FORMAT_AAC_LC;
  ASSERT_EQ(audio_render_->OpenAudioSink(config), OK);
  audio_render_->Start();

  auto track = mock_audio_device_->last_track();
  ASSERT_NE(track, nullptr);

  track->SetBufferDurationInUs(793000);
  track->SetPosition(44100, media::AudioTimestampQuality::PRECISE);
  track->SetFramesWritten(44100 * 3 - 1);

  audio_render_->RenderFrame(
      CreateTestAACFrame(3'000'000, {0x11, 0x22, 0x33, 0x44}));
  mock_task_runner_factory_->runner()->AdvanceTimeUs(1000);
  mock_task_runner_factory_->runner()->RunDueTasks();

  EXPECT_EQ(mock_avsync_controller_->GetAnchorMediaPts(), 3'023'220);
}

TEST_F(AVPAudioRenderTest, CompressedAnchorWaitsForPositionToAdvance) {
  media::audio_config_t config = media::DefaultAudioConfig;
  config.sample_rate = 44100;
  config.channel_layout = media::CHANNEL_LAYOUT_STEREO;
  config.format = media::AUDIO_FORMAT_AAC_LC;
  config.offload_info.format = media::AUDIO_FORMAT_AAC_LC;
  ASSERT_EQ(audio_render_->OpenAudioSink(config), OK);
  audio_render_->Start();

  auto track = mock_audio_device_->last_track();
  ASSERT_NE(track, nullptr);
  track->SetPosition(0);
  track->SetFramesWritten(44100);

  audio_render_->RenderFrame(
      CreateTestAACFrame(1'000'000, {0x11, 0x22, 0x33, 0x44}));
  mock_task_runner_factory_->runner()->AdvanceTimeUs(1000);
  mock_task_runner_factory_->runner()->RunDueTasks();

  EXPECT_EQ(mock_avsync_controller_->GetUpdateCount(), 0);
}

TEST_F(AVPAudioRenderTest, CompressedAnchorUsesPlayedFramesMediaPosition) {
  media::audio_config_t config = media::DefaultAudioConfig;
  config.sample_rate = 44100;
  config.channel_layout = media::CHANNEL_LAYOUT_STEREO;
  config.format = media::AUDIO_FORMAT_AAC_LC;
  config.offload_info.format = media::AUDIO_FORMAT_AAC_LC;
  ASSERT_EQ(audio_render_->OpenAudioSink(config), OK);
  audio_render_->Start();

  auto track = mock_audio_device_->last_track();
  ASSERT_NE(track, nullptr);
  track->SetPosition(1024);
  track->SetFramesWritten(44100);

  audio_render_->RenderFrame(
      CreateTestAACFrame(1'000'000, {0x11, 0x22, 0x33, 0x44}));
  mock_task_runner_factory_->runner()->AdvanceTimeUs(1000);
  mock_task_runner_factory_->runner()->RunDueTasks();

  EXPECT_EQ(mock_avsync_controller_->GetAnchorMediaPts(), 1'023'219);
}

TEST_F(AVPAudioRenderTest, CompressedTimestampDoesNotWrapAt32Bits) {
  media::audio_config_t config = media::DefaultAudioConfig;
  config.sample_rate = 44100;
  config.format = media::AUDIO_FORMAT_AAC_LC;
  config.offload_info.format = media::AUDIO_FORMAT_AAC_LC;
  ASSERT_EQ(audio_render_->OpenAudioSink(config), OK);
  audio_render_->Start();

  auto track = mock_audio_device_->last_track();
  ASSERT_NE(track, nullptr);
  track->SetPosition(int64_t{1} << 32);
  audio_render_->RenderFrame(
      CreateTestAACFrame(1'000'000, {0x11, 0x22, 0x33, 0x44}));
  mock_task_runner_factory_->runner()->AdvanceTimeUs(1000);
  mock_task_runner_factory_->runner()->RunDueTasks();

  EXPECT_GT(mock_avsync_controller_->GetUpdateCount(), 0);
  EXPECT_EQ(mock_avsync_controller_->GetAnchorMediaPts(), 1'023'220);
}

TEST_F(AVPAudioRenderTest, CompressedFramesAreNotRealTimePaced) {
  media::audio_config_t config = media::DefaultAudioConfig;
  config.sample_rate = 44100;
  config.channel_layout = media::CHANNEL_LAYOUT_STEREO;
  config.format = media::AUDIO_FORMAT_AAC_LC;
  config.offload_info.format = media::AUDIO_FORMAT_AAC_LC;
  ASSERT_EQ(audio_render_->OpenAudioSink(config), OK);
  audio_render_->Start();

  auto track = mock_audio_device_->last_track();
  ASSERT_NE(track, nullptr);
  track->SetPosition(0);

  const std::vector<uint8_t> payload = {0x11, 0x22, 0x33, 0x44};
  for (int i = 0; i < 10; ++i) {
    audio_render_->RenderFrame(CreateTestAACFrame(i * 23'220, payload));
  }

  for (int i = 0; i < 20; ++i) {
    mock_task_runner_factory_->runner()->RunDueTasks();
  }

  EXPECT_EQ(track->GetBytesWritten(), payload.size() * 10);
}

TEST_F(AVPAudioRenderTest, CompressedTrackStartsAfterPrerollQueued) {
  media::audio_config_t config = media::DefaultAudioConfig;
  config.sample_rate = 44100;
  config.channel_layout = media::CHANNEL_LAYOUT_STEREO;
  config.format = media::AUDIO_FORMAT_AAC_LC;
  config.offload_info.format = media::AUDIO_FORMAT_AAC_LC;
  ASSERT_EQ(audio_render_->OpenAudioSink(config), OK);
  audio_render_->Start();

  auto track = mock_audio_device_->last_track();
  ASSERT_NE(track, nullptr);
  EXPECT_FALSE(track->IsStarted());

  const std::vector<uint8_t> payload = {0x11, 0x22, 0x33, 0x44};
  for (int i = 0; i < 12; ++i) {
    audio_render_->RenderFrame(CreateTestAACFrame(i * 23'220, payload));
  }

  for (int i = 0; i < 24; ++i) {
    mock_task_runner_factory_->runner()->RunDueTasks();
  }

  EXPECT_TRUE(track->IsStarted());
}

}  // namespace player
}  // namespace ave
