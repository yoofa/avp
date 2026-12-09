// Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
#include "avplayer.h"
#include "base/buffer.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include "test/gtest.h"

namespace ave::player {
namespace {
using namespace std::chrono_literals;

bool WaitFor(const std::function<bool()>& predicate) {
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  while (!predicate()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

class Gate {
 public:
  void Close() {
    std::scoped_lock l(mutex_);
    open_ = false;
    entered = false;
  }
  void Open() {
    std::scoped_lock l(mutex_);
    open_ = true;
    cv_.notify_all();
  }
  void Wait() {
    std::unique_lock l(mutex_);
    entered = true;
    cv_.wait(l, [&] { return open_; });
  }
  std::atomic<bool> entered{false};

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool open_ = true;
};

class ControlledSource : public ContentSource {
 public:
  std::shared_ptr<Notify> Notification() { return notify(); }
  void Prepare() override {
    ++prepares;
    prepare.Wait();
  }
  void Start() override { ++starts; }
  void Pause() override { ++pauses; }
  void Resume() override { ++resumes; }
  void Stop() override {
    stop.Wait();
    ++stops;
  }
  status_t SeekTo(int64_t time, SeekMode) override {
    ++seeks;
    seek.Wait();
    position = time;
    return OK;
  }
  status_t DequeueAccessUnit(MediaType,
                             std::shared_ptr<media::MediaFrame>&) override {
    return WOULD_BLOCK;
  }
  std::shared_ptr<MediaMeta> GetFormat() override {
    return Format(MediaType::VIDEO);
  }
  std::shared_ptr<MediaMeta> GetTrackInfo(MediaType type) const override {
    if ((type == MediaType::AUDIO && audio) ||
        (type == MediaType::VIDEO && video)) {
      return Format(type);
    }
    return nullptr;
  }
  status_t GetDuration(int64_t* duration) override {
    ++metadata_reads;
    *duration = duration_us;
    return OK;
  }
  size_t GetTrackCount() const override {
    ++metadata_reads;
    return 1;
  }
  std::shared_ptr<MediaMeta> GetTrackInfo(size_t index) const override {
    ++metadata_reads;
    return index == 0 ? track_metadata : nullptr;
  }
  status_t SelectTrack(size_t index, bool select) override {
    selection_on_creator = std::this_thread::get_id() == creator_thread;
    ++selections;
    return index == 0 && select ? OK : INVALID_OPERATION;
  }
  status_t FeedMoreESData() override { return OK; }
  const std::thread::id creator_thread = std::this_thread::get_id();
  std::atomic<int64_t> duration_us{42000000};
  mutable std::atomic<int> metadata_reads{0};
  std::atomic<int> selections{0};
  std::atomic<bool> selection_on_creator{false};
  std::shared_ptr<MediaMeta> track_metadata = Format(MediaType::VIDEO);
  static std::shared_ptr<MediaMeta> Format(MediaType type) {
    auto format = std::make_shared<MediaMeta>();
    format->SetStreamType(type);
    if (type == MediaType::AUDIO) {
      format->SetCodec(media::CodecId::AVE_CODEC_ID_AAC)
          .SetSampleRate(44100)
          .SetChannelLayout(media::CHANNEL_LAYOUT_MONO);
    }
    format->SetMime(type == MediaType::AUDIO ? "audio/aac" : "video/avc");
    return format;
  }
  bool audio = false, video = true;
  std::atomic<int> prepares{0}, starts{0}, stops{0}, pauses{0}, resumes{0},
      seeks{0};
  std::atomic<int64_t> position{0};
  Gate prepare, stop, seek;
};

class NullAudioDevice : public media::AudioDevice {
 public:
  status_t Init() override { return OK; }
  std::shared_ptr<media::AudioTrack> CreateAudioTrack() override {
    return nullptr;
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
  status_t SetAudioInputDevice(int) override { return OK; }
  status_t SetAudioOutputDevice(int) override { return OK; }
};
class NullVideoSink : public media::VideoRender {
 public:
  void OnFrame(const std::shared_ptr<media::MediaFrame>&) override {}
};

class ControlledDecoder : public AVPDecoderBase {
 public:
  ControlledDecoder(std::shared_ptr<Message> notify, bool audio)
      : AVPDecoderBase(notify, nullptr),
        prototype_(notify->dup()),
        audio_(audio) {}
  void Eos(int64_t generation = 0) {
    auto msg = prototype_->dup();
    msg->setInt64("stream_generation", generation);
    msg->setInt32("what", AVPDecoder::kWhatEOS);
    msg->setInt32("is_audio", audio_);
    msg->post();
  }
  void Error() {
    auto msg = prototype_->dup();
    msg->setInt32("what", kWhatDecoderError);
    msg->setInt32("error", UNKNOWN_ERROR);
    msg->post();
  }
  Gate configure, shutdown, flush;
  std::atomic<int> starts{0}, pauses{0}, resumes{0}, flushes{0}, shutdowns{0};

 private:
  void OnConfigure(const std::shared_ptr<MediaMeta>&) override {
    configure.Wait();
  }
  void OnSetParameters(const std::shared_ptr<Message>&) override {}
  void OnSetVideoRender(const std::shared_ptr<VideoRender>&) override {}
  void OnStart() override { ++starts; }
  void OnPause() override { ++pauses; }
  void OnResume() override { ++resumes; }
  void OnPreview() override {}
  void OnFlush() override {
    ++flushes;
    flush.Wait();
  }
  void OnShutdown() override {
    ++shutdowns;
    shutdown.Wait();
  }
  bool DoRequestInputBuffers() override { return false; }
  const std::shared_ptr<Message> prototype_;
  const bool audio_;
};

class ControlledPlayer : public AvPlayer {
 public:
  explicit ControlledPlayer(
      std::shared_ptr<AVSyncControllerImpl> clock = nullptr)
      : AvPlayer(nullptr,
                 nullptr,
                 nullptr,
                 std::make_shared<NullAudioDevice>(),
                 true,
                 AudioPassthroughPolicy::ALWAYS_PCM,
                 false,
                 TunnelPlaybackConfig::OFF,
                 0,
                 std::move(clock)) {}
  std::shared_ptr<ControlledDecoder> Decoder(bool audio = false) {
    std::scoped_lock lock(mutex_);
    return audio ? audio_ : video_;
  }
  bool block_configure = false;
  bool fail_decoder = false;
  bool HasAudioAtVideoCreation() {
    std::scoped_lock lock(mutex_);
    return audio_at_video_creation_;
  }

 protected:
  std::shared_ptr<AVPDecoderBase> CreateSessionDecoder(
      bool audio,
      const std::shared_ptr<Message>& notify,
      const std::shared_ptr<AVPRender>&,
      const std::shared_ptr<MediaMeta>&,
      AVPDecoderFactory::DecoderType) override {
    if (fail_decoder) {
      return nullptr;
    }
    auto decoder = std::make_shared<ControlledDecoder>(notify, audio);
    if (block_configure) {
      decoder->configure.Close();
    }
    std::scoped_lock lock(mutex_);
    if (!audio) {
      audio_at_video_creation_ = audio_ != nullptr;
    }
    (audio ? audio_ : video_) = decoder;
    return decoder;
  }

 private:
  std::mutex mutex_;
  std::shared_ptr<ControlledDecoder> audio_, video_;
  bool audio_at_video_creation_ = false;
};

class Events : public Player::Listener {
 public:
  void OnPrepared(status_t) override { ++prepared; }
  void OnSubtitleTracksChanged() override { ++track_changes; }
  void OnSubtitleError(int32_t id, status_t) override { subtitle_error = id; }
  std::atomic<int> track_changes{0}, subtitle_error{-1};
  void OnDataSourceSet(status_t result) override {
    install_result = result;
    ++installed;
  }
  void OnSeekComplete() override { ++seek; }
  void OnCompletion() override { ++completed; }
  void OnError(status_t) override { ++errors; }
  std::atomic<int> prepared{0}, installed{0}, seek{0}, completed{0}, errors{0};
  std::atomic<status_t> install_result{OK};
};

class TestMediaClock final : public AVSyncControllerImpl {
 public:
  int64_t GetCurrentSystemTimeUs() const override { return now.load(); }
  std::atomic<int64_t> now{1000000};
};

class PlayerLifecycleTest : public testing::Test {
 protected:
  void SetUp() override {
    player = std::make_shared<ControlledPlayer>(clock);
    source = std::make_shared<ControlledSource>();
    events = std::make_shared<Events>();
    ASSERT_EQ(player->Init(), OK);
    player->SetListener(events);
    player->SetVideoRender(std::make_shared<NullVideoSink>());
    ASSERT_EQ(player->SetDataSource(source), OK);
    ASSERT_TRUE(WaitFor([&] { return events->installed == 1; }));
  }
  void TearDown() override {
    source->prepare.Open();
    source->stop.Open();
    source->seek.Open();
    for (bool audio : {true, false}) {
      if (auto d = player->Decoder(audio)) {
        d->configure.Open();
        d->flush.Open();
        d->shutdown.Open();
      }
    }
    player->Release();
  }
  void State(PlayerState expected) {
    ASSERT_TRUE(WaitFor([&] { return player->GetState() == expected; }));
  }
  void Prepare() {
    const int count = source->prepares;
    ASSERT_EQ(player->Prepare(), OK);
    ASSERT_TRUE(WaitFor([&] { return source->prepares > count; }));
    source->Notification()->OnPrepared(OK);
    State(PlayerState::kPrepared);
  }
  void Play() {
    Prepare();
    player->Start();
    State(PlayerState::kPlaying);
    ASSERT_TRUE(WaitFor([&] { return player->Decoder() != nullptr; }));
  }
  void Barrier() {
    const int count = events->installed;
    player->SetDataSource(source);  // Rejected but acknowledged in queue order.
    ASSERT_TRUE(WaitFor([&] { return events->installed > count; }));
  }
  std::shared_ptr<TestMediaClock> clock = std::make_shared<TestMediaClock>();
  std::shared_ptr<ControlledPlayer> player;
  std::shared_ptr<ControlledSource> source;
  std::shared_ptr<Events> events;
};

class SubtitleBytes : public DataSource {
 public:
  explicit SubtitleBytes(std::string bytes) : bytes_(std::move(bytes)) {}
  status_t InitCheck() const override { return OK; }
  status_t GetSize(off64_t* n) override {
    *n = static_cast<off64_t>(bytes_.size());
    return OK;
  }
  ssize_t ReadAt(off64_t at, void* dst, size_t size) override {
    gate.Wait();
    if (at < 0 || static_cast<size_t>(at) >= bytes_.size()) {
      return 0;
    }
    auto n = std::min(bytes_.size() - static_cast<size_t>(at), size);
    std::memcpy(dst, bytes_.data() + at, n);
    return static_cast<ssize_t>(n);
  }
  Gate gate;

 private:
  std::string bytes_;
};
class SubtitleCapture : public SubtitleOutput {
 public:
  void OnCues(std::shared_ptr<const SubtitleCueGroup> group) override {
    std::scoped_lock lock(mutex_);
    current_ = std::move(group);
  }
  std::string Text() {
    std::scoped_lock lock(mutex_);
    if (!current_ || current_->cues.empty()) {
      return {};
    }
    return std::get<std::string>(current_->cues.front()->content);
  }

 private:
  std::mutex mutex_;
  std::shared_ptr<const SubtitleCueGroup> current_;
};

TEST_F(PlayerLifecycleTest, SubtitleSwitchesLeaveAudioVideoAndClockAlone) {
  source->audio = true;
  Play();
  auto video = player->Decoder();
  auto audio = player->Decoder(true);
  ASSERT_TRUE(video && audio);
  auto out = std::make_shared<SubtitleCapture>();
  player->SetSubtitleOutput(out);
  auto add = [&](std::string title) {
    return player->AddSubtitleSource(
        title, std::make_shared<SubtitleBytes>(
                   "1\n00:00:00,000 --> 00:00:30,000\n" + title));
  };
  auto a = add("A"), b = add("B"), c = add("C");
  ASSERT_TRUE(WaitFor([&] { return events->track_changes == 3; }));
  EXPECT_EQ(player->GetTrackCount(), 4U);
  EXPECT_TRUE(out->Text().empty());
  for (auto id : {a, b, c}) {
    ASSERT_EQ(player->SelectTrack(id, true), OK);
  }
  EXPECT_EQ(out->Text(), "C");
  player->Pause();
  State(PlayerState::kPaused);
  ASSERT_EQ(player->SelectTrack(b, true), OK);
  EXPECT_EQ(out->Text(), "B");
  int bad =
      player->AddSubtitleSource("bad", std::make_shared<SubtitleBytes>("bad"));
  ASSERT_TRUE(WaitFor([&] { return events->subtitle_error == bad; }));
  EXPECT_EQ(out->Text(), "B");
  auto replacement = std::make_shared<SubtitleCapture>();
  player->SetSubtitleOutput(replacement);
  Barrier();
  EXPECT_TRUE(out->Text().empty());
  EXPECT_EQ(replacement->Text(), "B");
  player->SetSubtitleDelay(1000000);
  Barrier();
  EXPECT_TRUE(replacement->Text().empty());
  player->SetSubtitleDelay(-1000000);
  Barrier();
  EXPECT_EQ(replacement->Text(), "B");
  player->RemoveSubtitleSource(a);
  Barrier();
  ASSERT_EQ(player->SelectTrack(c, true), OK);
  EXPECT_EQ(replacement->Text(), "C");
  player->RemoveSubtitleSource(c);
  Barrier();
  EXPECT_TRUE(replacement->Text().empty());
  EXPECT_EQ(video, player->Decoder());
  EXPECT_EQ(audio, player->Decoder(true));
  EXPECT_EQ(audio->flushes, 0);
  EXPECT_EQ(video->flushes, 0);
  EXPECT_EQ(source->seeks, 0);
  EXPECT_EQ(source->selections, 0);
  EXPECT_EQ(player->GetState(), PlayerState::kPaused);
}
TEST_F(PlayerLifecycleTest,
       SubtitleDeadlinesFollowSharedClockAcrossBufferingAndRate) {
  Play();
  auto output = std::make_shared<SubtitleCapture>();
  player->SetSubtitleOutput(output);
  auto id = player->AddSubtitleSource(
      "clock", std::make_shared<SubtitleBytes>(
                   "00:00:00,020 --> 00:00:00,100\nfirst\n\n00:00:00,100 --> "
                   "00:00:00,140\nsecond"));
  ASSERT_TRUE(WaitFor([&] { return events->track_changes == 1; }));
  clock->UpdateAnchor(0, clock->now, 1000000);
  ASSERT_EQ(player->SelectTrack(id, true), OK);
  EXPECT_TRUE(output->Text().empty());
  clock->now += 30000;
  ASSERT_TRUE(WaitFor([&] { return output->Text() == "first"; }));
  source->Notification()->OnBufferingStart();
  Barrier();
  clock->now += 1000000;
  player->SetSubtitleDelay(0);
  Barrier();
  EXPECT_EQ(output->Text(), "first");
  source->Notification()->OnBufferingEnd();
  Barrier();
  player->SetPlaybackRate(2);
  Barrier();
  clock->now += 40000;
  ASSERT_TRUE(WaitFor([&] { return output->Text() == "second"; }));
  clock->now += 20000;
  ASSERT_TRUE(WaitFor([&] { return output->Text().empty(); }));
}
TEST_F(PlayerLifecycleTest, RemovedOrResetPendingSubtitleCannotPublish) {
  Prepare();
  auto bytes =
      std::make_shared<SubtitleBytes>("00:00:00,000 --> 00:00:01,000\ntext");
  bytes->gate.Close();
  int id = player->AddSubtitleSource("pending", bytes);
  EXPECT_TRUE(WaitFor([&] { return bytes->gate.entered.load(); }));
  player->RemoveSubtitleSource(id);
  Barrier();
  bytes->gate.Open();
  auto second =
      std::make_shared<SubtitleBytes>("00:00:00,000 --> 00:00:01,000\nlate");
  second->gate.Close();
  player->AddSubtitleSource("reset", second);
  EXPECT_TRUE(WaitFor([&] { return second->gate.entered.load(); }));
  player->Reset();
  State(PlayerState::kIdle);
  second->gate.Open();
  player->Release();
  EXPECT_EQ(events->subtitle_error, -1);
  EXPECT_EQ(events->track_changes, 1);
  EXPECT_EQ(player->GetTrackCount(), 0U);
}
class PlayerTunnelTest
    : public testing::TestWithParam<
          std::tuple<AudioPassthroughPolicy, TunnelPlaybackConfig>> {};

TEST_P(PlayerTunnelTest, SelectedTunnelAudioOpenFailureIsTerminal) {
  class AudioDevice : public NullAudioDevice {
   public:
    bool IsFormatSupported(const media::AudioConfig& config) override {
      queried_format = config.format;
      return config.hw_av_sync && config.audio_session_id == 42 &&
             config.sample_rate == 44100 &&
             config.channel_layout == media::CHANNEL_LAYOUT_MONO;
    }
    std::shared_ptr<media::AudioTrack> CreateAudioTrack() override {
      ++opens;
      return nullptr;
    }
    media::audio_format_t queried_format = media::AUDIO_FORMAT_INVALID;
    std::atomic<int> opens{0};
  };
  class Factory : public media::CodecFactory {
   public:
    bool SupportsTunnel(const media::CodecConfig& config) override {
      return config.tunnel_audio_session_id == 42 && config.video_render &&
             config.GetMime() == "video/avc";
    }
    std::shared_ptr<media::Codec> CreateCodec(
        const media::CodecConfig&) override {
      ADD_FAILURE() << "Decoder creation after tunnel audio open failed";
      return nullptr;
    }
    std::vector<media::CodecInfo> GetSupportedCodecs() override { return {}; }
    std::string name() const override { return "test"; }
    int16_t priority() const override { return 0; }
  };
  const auto [policy, tunnel] = GetParam();
  auto audio = std::make_shared<AudioDevice>();
  auto player =
      std::make_shared<AvPlayer>(nullptr, nullptr, std::make_shared<Factory>(),
                                 audio, true, policy, false, tunnel, 42);
  auto source = std::make_shared<ControlledSource>();
  source->audio = true;
  auto events = std::make_shared<Events>();
  ASSERT_EQ(player->Init(), OK);
  player->SetListener(events);
  player->SetVideoRender(std::make_shared<NullVideoSink>());
  ASSERT_EQ(player->SetDataSource(source), OK);
  ASSERT_TRUE(WaitFor([&] { return events->installed == 1; }));
  ASSERT_EQ(player->Prepare(), OK);
  ASSERT_TRUE(WaitFor([&] { return source->prepares == 1; }));
  source->Notification()->OnPrepared(OK);
  ASSERT_TRUE(WaitFor([&] { return events->prepared == 1; }));
  player->Start();
  EXPECT_TRUE(WaitFor([&] { return events->errors == 1; }));
  EXPECT_EQ(player->GetState(), PlayerState::kError);
  player->Release();
  EXPECT_EQ(audio->opens, 1);
  EXPECT_EQ(audio->queried_format,
            tunnel == TunnelPlaybackConfig::FORCE ? media::AUDIO_FORMAT_INVALID
            : policy == AudioPassthroughPolicy::PREFER_PASSTHROUGH
                ? media::AUDIO_FORMAT_AAC_LC
                : media::AUDIO_FORMAT_PCM_16_BIT);
}

// GoogleTest expands this macro using std::tuple_size<T>::value.
// NOLINTNEXTLINE(modernize-type-traits)
INSTANTIATE_TEST_SUITE_P(
    AudioPolicy,
    PlayerTunnelTest,
    testing::Combine(
        testing::Values(AudioPassthroughPolicy::ALWAYS_PCM,
                        AudioPassthroughPolicy::AUTO,
                        AudioPassthroughPolicy::PREFER_PASSTHROUGH),
        testing::Values(TunnelPlaybackConfig::PREFER,
                        TunnelPlaybackConfig::FORCE)));

TEST_F(PlayerLifecycleTest, CreatesAudioDecoderBeforeVideoDecoder) {
  source->audio = true;
  Play();
  ASSERT_NE(player->Decoder(true), nullptr);
  EXPECT_TRUE(player->HasAudioAtVideoCreation());
}

TEST_F(PlayerLifecycleTest, QueriesUseIndependentMetadataWithoutCallingSource) {
  const std::array<uint8_t, 3> private_data = {1, 2, 3};
  source->track_metadata->SetPrivateData(private_data.size(),
                                         private_data.data());
  int duration = 0;
  EXPECT_EQ(player->GetDuration(&duration), INVALID_OPERATION);
  EXPECT_EQ(player->GetTrackCount(), 0U);
  Prepare();
  const int reads = source->metadata_reads;
  EXPECT_EQ(player->GetDuration(nullptr), BAD_VALUE);
  EXPECT_EQ(player->GetDuration(&duration), OK);
  EXPECT_EQ(duration, 42000);
  EXPECT_EQ(player->GetTrackCount(), 1U);
  auto first = player->GetTrackInfo(0);
  ASSERT_NE(first, nullptr);
  first->SetMime("modified");
  first->private_data()->data()[0] = 99;
  auto second = player->GetTrackInfo(0);
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(second->mime(), "video/avc");
  EXPECT_EQ(second->private_data()->data()[0], 1);
  EXPECT_EQ(source->track_metadata->private_data()->data()[0], 1);
  EXPECT_EQ(player->GetTrackInfo(1), nullptr);
  EXPECT_EQ(source->metadata_reads, reads);
  source->stop.Close();
  player->Reset();
  ASSERT_TRUE(WaitFor([&] { return source->stop.entered.load(); }));
  EXPECT_EQ(player->GetDuration(&duration), INVALID_OPERATION);
  EXPECT_EQ(player->GetTrackCount(), 0U);
  EXPECT_EQ(player->GetTrackInfo(0), nullptr);
  EXPECT_EQ(first->mime(), "modified");
  EXPECT_EQ(source->metadata_reads, reads);
  source->stop.Open();
  State(PlayerState::kIdle);
}

TEST_F(PlayerLifecycleTest, TrackSelectionReturnsSourceResultOnPlayerLooper) {
  EXPECT_EQ(player->SelectTrack(0, true), INVALID_OPERATION);
  EXPECT_EQ(source->selections, 0);
  Prepare();
  EXPECT_EQ(player->SelectTrack(0, true), OK);
  EXPECT_EQ(source->selections, 1);
  EXPECT_FALSE(source->selection_on_creator);
  EXPECT_EQ(player->SelectTrack(0, false), INVALID_OPERATION);
  EXPECT_EQ(player->SelectTrack(5, true), BAD_VALUE);
  EXPECT_EQ(source->selections, 2);
  player->Release();
  EXPECT_EQ(player->SelectTrack(0, true), INVALID_OPERATION);
}

TEST_F(PlayerLifecycleTest, TrackSelectionDoesNotAccessSourceDuringCleanup) {
  Prepare();
  source->stop.Close();
  player->Reset();
  ASSERT_TRUE(WaitFor([&] { return source->stop.entered.load(); }));
  EXPECT_EQ(player->SelectTrack(0, true), INVALID_OPERATION);
  EXPECT_EQ(source->selections, 0);
  source->stop.Open();
  State(PlayerState::kIdle);
}

TEST_F(PlayerLifecycleTest, MetadataRefreshesOnHintsAndIgnoresOldSession) {
  Prepare();
  auto old = source->Notification();
  source->duration_us = 63000000;
  old->OnFlagsChanged(ContentSource::FLAG_DYNAMIC_DURATION);
  Barrier();
  int duration = 0;
  EXPECT_EQ(player->GetDuration(&duration), OK);
  EXPECT_EQ(duration, 63000);
  source->stop.Close();
  player->Reset();
  State(PlayerState::kResetting);
  ASSERT_TRUE(WaitFor([&] { return source->stop.entered.load(); }));
  const int reads = source->metadata_reads;
  old->OnFlagsChanged(ContentSource::FLAG_DYNAMIC_DURATION);
  Barrier();
  EXPECT_EQ(player->GetDuration(&duration), INVALID_OPERATION);
  EXPECT_EQ(source->metadata_reads, reads);
  source->stop.Open();
  State(PlayerState::kIdle);
}

TEST_F(PlayerLifecycleTest, TrackSelectionIsRejectedWhileSeekIsActive) {
  Play();
  source->seek.Close();
  player->SeekTo(100, SEEK_PREVIOUS_SYNC);
  ASSERT_TRUE(WaitFor([&] { return source->seek.entered.load(); }));
  EXPECT_EQ(player->SelectTrack(0, true), INVALID_OPERATION);
  EXPECT_EQ(source->selections, 0);
  source->seek.Open();
  ASSERT_TRUE(WaitFor([&] { return events->seek == 1; }));
}

TEST_F(PlayerLifecycleTest, BasicLifecycleAndDuplicateCommands) {
  EXPECT_EQ(player->GetState(), PlayerState::kIdle);
  Play();
  auto decoder = player->Decoder();
  player->Start();
  player->Start();
  Barrier();
  EXPECT_EQ(decoder->starts, 1);
  player->Pause();
  State(PlayerState::kPaused);
  player->Pause();
  Barrier();
  ASSERT_TRUE(WaitFor([&] { return decoder->pauses == 1; }));
  player->Start();
  State(PlayerState::kPlaying);
  EXPECT_EQ(player->StopSync(), OK);
  EXPECT_EQ(player->GetState(), PlayerState::kStopped);
  EXPECT_EQ(decoder->shutdowns, 1);
  player->Stop();
  player->Start();
  Barrier();
  EXPECT_EQ(player->GetState(), PlayerState::kStopped);
  Prepare();
  player->Start();
  State(PlayerState::kPlaying);
  EXPECT_EQ(source->prepares, 2);
}
TEST_F(PlayerLifecycleTest, PendingStartsAreCoalesced) {
  player->Prepare();
  State(PlayerState::kPreparing);
  player->Start();
  player->Start();
  player->Start();
  Barrier();
  ASSERT_TRUE(WaitFor([&] { return source->Notification() != nullptr; }));
  source->Notification()->OnPrepared(OK);
  State(PlayerState::kPlaying);
  EXPECT_TRUE(WaitFor([&] { return source->starts == 1; }));
}
TEST_F(PlayerLifecycleTest, PauseCancelsPendingStart) {
  player->Prepare();
  player->Start();
  player->Pause();
  Barrier();
  ASSERT_TRUE(WaitFor([&] { return source->Notification() != nullptr; }));
  source->Notification()->OnPrepared(OK);
  State(PlayerState::kPrepared);
  Barrier();
  EXPECT_EQ(source->starts, 0);
}
TEST_F(PlayerLifecycleTest, PrepareFailureCancelsStart) {
  player->Prepare();
  player->Start();
  Barrier();
  ASSERT_TRUE(WaitFor([&] { return source->Notification() != nullptr; }));
  source->Notification()->OnPrepared(UNKNOWN_ERROR);
  State(PlayerState::kError);
  EXPECT_TRUE(WaitFor([&] { return events->errors == 1; }));
  EXPECT_EQ(source->starts, 0);
  player->Reset();
  State(PlayerState::kIdle);
}
TEST_F(PlayerLifecycleTest, SourceNotificationExpiresAfterReset) {
  Prepare();
  ASSERT_NE(source->Notification(), nullptr);
  ASSERT_EQ(player->Reset(), OK);
  State(PlayerState::kIdle);
  EXPECT_EQ(source->Notification(), nullptr);
}
TEST_F(PlayerLifecycleTest, StopDuringPrepareIgnoresOldCompletionAndError) {
  source->stop.Close();
  player->Prepare();
  player->Start();
  Barrier();
  ASSERT_TRUE(WaitFor([&] { return source->Notification() != nullptr; }));
  auto old = source->Notification();
  player->Stop();
  State(PlayerState::kStopping);
  ASSERT_TRUE(WaitFor([&] { return source->stop.entered.load(); }));
  old->OnPrepared(OK);
  old->OnError(UNKNOWN_ERROR);
  Barrier();
  EXPECT_EQ(player->GetState(), PlayerState::kStopping);
  source->stop.Open();
  State(PlayerState::kStopped);
  player->Prepare();
  State(PlayerState::kPreparing);
  ASSERT_TRUE(WaitFor([&] { return source->Notification() != nullptr; }));
  source->Notification()->OnPrepared(OK);
  State(PlayerState::kPrepared);
}
TEST_F(PlayerLifecycleTest, ResetWaitsForPrepareAndSourceBarrier) {
  source->prepare.Close();
  source->stop.Close();
  player->Prepare();
  player->Start();
  ASSERT_TRUE(WaitFor([&] { return source->prepare.entered.load(); }));
  auto old = source->Notification();
  player->Reset();
  State(PlayerState::kResetting);
  old->OnPrepared(OK);
  Barrier();
  EXPECT_EQ(player->GetState(), PlayerState::kResetting);
  source->prepare.Open();
  ASSERT_TRUE(WaitFor([&] { return source->stop.entered.load(); }));
  source->stop.Open();
  State(PlayerState::kIdle);
  auto replacement = std::make_shared<ControlledSource>();
  player->SetDataSource(replacement);
  player->Prepare();
  State(PlayerState::kPreparing);
  EXPECT_EQ(player->GetState(), PlayerState::kPreparing);
  ASSERT_TRUE(WaitFor([&] { return replacement->Notification() != nullptr; }));
  replacement->Notification()->OnPrepared(OK);
  State(PlayerState::kPrepared);
  player->Start();
  State(PlayerState::kPlaying);
}
TEST_F(PlayerLifecycleTest, ShutdownWaitsForBothDecodersAndResetUpgradesStop) {
  source->audio = true;
  Play();
  ASSERT_TRUE(WaitFor([&] { return player->Decoder(true) != nullptr; }));
  auto audio = player->Decoder(true), video = player->Decoder();
  video->shutdown.Close();
  player->Stop();
  State(PlayerState::kStopping);
  ASSERT_TRUE(WaitFor(
      [&] { return audio->shutdowns == 1 && video->shutdown.entered; }));
  player->Reset();
  State(PlayerState::kResetting);
  player->Stop();
  player->Reset();
  Barrier();
  EXPECT_EQ(video->shutdowns, 1);
  video->shutdown.Open();
  State(PlayerState::kIdle);
  video->Error();
  audio->Eos();
  Barrier();
  EXPECT_EQ(player->GetState(), PlayerState::kIdle);
}
TEST_F(PlayerLifecycleTest, StopDuringDecoderConfiguration) {
  player->block_configure = true;
  Play();
  auto decoder = player->Decoder();
  ASSERT_TRUE(WaitFor([&] { return decoder->configure.entered.load(); }));
  player->Stop();
  State(PlayerState::kStopping);
  decoder->configure.Open();
  State(PlayerState::kStopped);
  EXPECT_EQ(decoder->shutdowns, 1);
}
TEST_F(PlayerLifecycleTest, BufferingEndDoesNotUndoClientPause) {
  Play();
  auto decoder = player->Decoder();
  source->Notification()->OnBufferingStart();
  player->Pause();
  source->Notification()->OnBufferingEnd();
  Barrier();
  EXPECT_EQ(player->GetState(), PlayerState::kPaused);
  EXPECT_EQ(decoder->resumes, 0);
  player->Start();
  State(PlayerState::kPlaying);
  EXPECT_TRUE(WaitFor([&] { return decoder->resumes == 1; }));
}
TEST_F(PlayerLifecycleTest, SeeksCoalesceAndWaitForFlushAndSource) {
  Play();
  auto decoder = player->Decoder();
  decoder->flush.Close();
  source->seek.Close();
  player->SeekTo(10000, SEEK_PREVIOUS_SYNC);
  ASSERT_TRUE(WaitFor([&] { return decoder->flush.entered.load(); }));
  player->SeekTo(20000, SEEK_PREVIOUS_SYNC);
  player->SeekTo(30000, SEEK_PREVIOUS_SYNC);
  Barrier();
  EXPECT_EQ(source->seeks, 0);
  EXPECT_EQ(events->seek, 0);
  decoder->flush.Open();
  ASSERT_TRUE(WaitFor([&] { return source->seek.entered.load(); }));
  EXPECT_EQ(events->seek, 0);
  source->seek.Open();
  EXPECT_TRUE(WaitFor([&] { return events->seek == 1; }));
  EXPECT_EQ(source->position, 30000000);
  EXPECT_EQ(source->seeks, 1);
  EXPECT_EQ(decoder->flushes, 1);
  EXPECT_EQ(player->GetState(), PlayerState::kPlaying);
}
TEST_F(PlayerLifecycleTest, SeekQueuedDuringSourceIoReusesSuspendedOutput) {
  Play();
  auto decoder = player->Decoder();
  source->seek.Close();
  player->SeekTo(10000, SEEK_PREVIOUS_SYNC);
  ASSERT_TRUE(WaitFor([&] { return source->seek.entered.load(); }));
  player->SeekTo(20000, SEEK_PREVIOUS_SYNC);
  Barrier();
  source->seek.Open();
  ASSERT_TRUE(WaitFor([&] { return events->seek == 1; }));
  EXPECT_EQ(source->seeks, 2);
  EXPECT_EQ(source->position, 20000000);
  EXPECT_EQ(decoder->flushes, 1);
  EXPECT_TRUE(WaitFor([&] { return decoder->resumes == 1; }));
}
TEST_F(PlayerLifecycleTest, PausedSeekPreservesPause) {
  Play();
  player->Pause();
  State(PlayerState::kPaused);
  player->SeekTo(2000, SEEK_PREVIOUS_SYNC);
  ASSERT_TRUE(WaitFor([&] { return events->seek == 1; }));
  EXPECT_EQ(player->GetState(), PlayerState::kPaused);
  EXPECT_EQ(player->Decoder()->resumes, 0);
}
TEST_F(PlayerLifecycleTest, SeekInterruptedByStopCannotResume) {
  Play();
  source->seek.Close();
  auto decoder = player->Decoder();
  player->SeekTo(100, SEEK_PREVIOUS_SYNC);
  ASSERT_TRUE(WaitFor([&] { return source->seek.entered.load(); }));
  player->Stop();
  State(PlayerState::kStopping);
  source->seek.Open();
  State(PlayerState::kStopped);
  EXPECT_EQ(events->seek, 0);
  EXPECT_EQ(decoder->resumes, 0);
}
TEST_F(PlayerLifecycleTest, SeekInterruptedByResetCannotResume) {
  Play();
  source->seek.Close();
  auto decoder = player->Decoder();
  player->SeekTo(100, SEEK_PREVIOUS_SYNC);
  ASSERT_TRUE(WaitFor([&] { return source->seek.entered.load(); }));
  player->Reset();
  State(PlayerState::kResetting);
  source->seek.Open();
  State(PlayerState::kIdle);
  EXPECT_EQ(events->seek, 0);
  EXPECT_EQ(decoder->resumes, 0);
}
TEST_F(PlayerLifecycleTest, VideoOnlyCompletionAndRestart) {
  Play();
  auto decoder = player->Decoder();
  decoder->Eos();
  State(PlayerState::kPlaybackCompleted);
  decoder->Eos();
  Barrier();
  EXPECT_EQ(events->completed, 1);
  player->Start();
  State(PlayerState::kPlaying);
  ASSERT_TRUE(WaitFor([&] { return source->seeks == 1; }));
  EXPECT_EQ(source->position, 0);
  EXPECT_EQ(events->seek, 0);
}
TEST_F(PlayerLifecycleTest, AudioOnlyCompletion) {
  source->audio = true;
  source->video = false;
  Prepare();
  player->Start();
  State(PlayerState::kPlaying);
  ASSERT_TRUE(WaitFor([&] { return player->Decoder(true) != nullptr; }));
  player->Decoder(true)->Eos();
  State(PlayerState::kPlaybackCompleted);
  EXPECT_EQ(events->completed, 1);
}
TEST_F(PlayerLifecycleTest, BothTracksMustComplete) {
  source->audio = true;
  Play();
  ASSERT_TRUE(WaitFor([&] { return player->Decoder(true) != nullptr; }));
  player->Decoder(true)->Eos();
  Barrier();
  EXPECT_EQ(events->completed, 0);
  player->Decoder()->Eos();
  State(PlayerState::kPlaybackCompleted);
  EXPECT_EQ(events->completed, 1);
}
TEST_F(PlayerLifecycleTest, IllegalCommandsAreNotMediaErrors) {
  player->Start();
  player->Pause();
  player->SeekTo(0, SEEK_PREVIOUS_SYNC);
  Barrier();
  EXPECT_EQ(player->GetState(), PlayerState::kIdle);
  EXPECT_EQ(events->errors, 0);
  EXPECT_EQ(player->SeekTo(-1, SEEK_PREVIOUS_SYNC), BAD_VALUE);
  EXPECT_EQ(player->SetDataSource(std::shared_ptr<ContentSource>()), BAD_VALUE);
}
TEST_F(PlayerLifecycleTest, RendererCanBeReplacedAndDetached) {
  Play();
  player->SetVideoRender(nullptr);
  player->SetVideoRender(std::make_shared<NullVideoSink>());
  Barrier();
  EXPECT_EQ(player->GetState(), PlayerState::kPlaying);
}
TEST_F(PlayerLifecycleTest, SnapshotCanBeReadDuringRepeatedTransitions) {
  Play();
  std::atomic<bool> done{false};
  std::thread reader([&] {
    while (!done) {
      auto state = player->GetState();
      EXPECT_LE(state, PlayerState::kError);
    }
  });
  for (int i = 0; i < 50; ++i) {
    player->Pause();
    player->Start();
  }
  Barrier();
  done = true;
  reader.join();
  EXPECT_EQ(player->GetState(), PlayerState::kPlaying);
}
TEST_F(PlayerLifecycleTest, ReleaseWaitsForShutdownAndRejectsNewCommands) {
  Play();
  auto decoder = player->Decoder();
  decoder->shutdown.Close();
  std::atomic<bool> returned{false};
  std::thread releaser([&] {
    player->Release();
    returned = true;
  });
  EXPECT_TRUE(WaitFor([&] { return decoder->shutdown.entered.load(); }));
  EXPECT_FALSE(returned);
  EXPECT_EQ(player->Start(), INVALID_OPERATION);
  decoder->shutdown.Open();
  releaser.join();
  EXPECT_TRUE(returned);
  EXPECT_EQ(player->GetState(), PlayerState::kIdle);
}
TEST_F(PlayerLifecycleTest, ReleaseDuringPreparing) {
  source->prepare.Close();
  player->Prepare();
  ASSERT_TRUE(WaitFor([&] { return source->prepare.entered.load(); }));
  std::atomic<bool> returned{false};
  std::thread releaser([&] {
    player->Release();
    returned = true;
  });
  State(PlayerState::kResetting);
  EXPECT_FALSE(returned);
  source->prepare.Open();
  releaser.join();
  EXPECT_TRUE(returned);
}
TEST_F(PlayerLifecycleTest, ReleaseDuringSeekAndReset) {
  Play();
  source->seek.Close();
  player->SeekTo(100, SEEK_PREVIOUS_SYNC);
  ASSERT_TRUE(WaitFor([&] { return source->seek.entered.load(); }));
  player->Reset();
  State(PlayerState::kResetting);
  std::thread releaser([&] { player->Release(); });
  source->seek.Open();
  releaser.join();
  EXPECT_EQ(player->Start(), INVALID_OPERATION);
}
TEST_F(PlayerLifecycleTest, ReleaseBreaksAllPlayerReferences) {
  Play();
  player->Release();
  std::weak_ptr<AvPlayer> weak = player;
  auto saved = std::move(player);
  saved.reset();
  EXPECT_TRUE(weak.expired());
  player = std::make_shared<ControlledPlayer>();
  player->Init();
}

TEST_F(PlayerLifecycleTest, OldDecoderErrorCannotFailNewPlayingSession) {
  Play();
  auto old = player->Decoder();
  ASSERT_EQ(player->StopSync(), OK);
  Prepare();
  player->Start();
  State(PlayerState::kPlaying);
  old->Error();
  old->Eos();
  Barrier();
  EXPECT_EQ(player->GetState(), PlayerState::kPlaying);
  EXPECT_EQ(events->errors, 0);
  EXPECT_EQ(events->completed, 0);
}

TEST_F(PlayerLifecycleTest, DecoderCreationFailureCanRecoverAfterReset) {
  player->fail_decoder = true;
  Prepare();
  player->Start();
  State(PlayerState::kError);
  ASSERT_TRUE(WaitFor([&] { return events->errors == 1; }));
  player->Reset();
  State(PlayerState::kIdle);
  player->fail_decoder = false;
  player->SetDataSource(source);
  ASSERT_TRUE(WaitFor([&] { return events->installed == 2; }));
  Play();
  EXPECT_NE(player->Decoder(), nullptr);
}

TEST_F(PlayerLifecycleTest, OldEosCannotCompletePlaybackAfterSeek) {
  Play();
  auto decoder = player->Decoder();
  player->SeekTo(100, SEEK_PREVIOUS_SYNC);
  ASSERT_TRUE(WaitFor([&] { return events->seek == 1; }));
  decoder->Eos(0);
  Barrier();
  EXPECT_EQ(events->completed, 0);
  decoder->Eos(1);
  State(PlayerState::kPlaybackCompleted);
}

TEST_F(PlayerLifecycleTest, BufferingLeavesSourceRunningToRefill) {
  Play();
  source->Notification()->OnBufferingStart();
  Barrier();
  EXPECT_EQ(player->GetState(), PlayerState::kPlaying);
  EXPECT_EQ(source->pauses, 0);
  player->Pause();
  State(PlayerState::kPaused);
  EXPECT_TRUE(WaitFor([&] { return source->pauses == 1; }));
  player->Start();
  State(PlayerState::kPlaying);
  Barrier();
  EXPECT_EQ(player->Decoder()->resumes, 0);
  source->Notification()->OnBufferingEnd();
  Barrier();
  EXPECT_TRUE(WaitFor([&] { return player->Decoder()->resumes == 1; }));
}

TEST_F(PlayerLifecycleTest, ReleaseDuringStoppingReusesShutdown) {
  Play();
  auto decoder = player->Decoder();
  decoder->shutdown.Close();
  player->Stop();
  State(PlayerState::kStopping);
  ASSERT_TRUE(WaitFor([&] { return decoder->shutdown.entered.load(); }));
  std::thread releaser([&] { player->Release(); });
  State(PlayerState::kResetting);
  decoder->shutdown.Open();
  releaser.join();
  EXPECT_EQ(decoder->shutdowns, 1);
}

TEST_F(PlayerLifecycleTest, ReleaseDuringSeekingWaitsForSource) {
  Play();
  source->seek.Close();
  player->SeekTo(100, SEEK_PREVIOUS_SYNC);
  ASSERT_TRUE(WaitFor([&] { return source->seek.entered.load(); }));
  std::atomic<bool> returned{false};
  std::thread releaser([&] {
    player->Release();
    returned = true;
  });
  State(PlayerState::kResetting);
  EXPECT_FALSE(returned);
  source->seek.Open();
  releaser.join();
  EXPECT_TRUE(returned);
  EXPECT_EQ(events->seek, 0);
}

class ReentrantEvents : public Player::Listener {
 public:
  void OnPrepared(status_t) override {
    auto owner = player.lock();
    stop_result = owner->StopSync();
    owner->Release();  // Rejected on Player Looper; must not deadlock or close.
    owner->Start();
    called = true;
  }
  std::weak_ptr<Player> player;
  std::atomic<status_t> stop_result{OK};
  std::atomic<bool> called{false};
};
TEST_F(PlayerLifecycleTest, ListenerCanSubmitCommandsButCannotJoinItself) {
  auto listener = std::make_shared<ReentrantEvents>();
  listener->player = player;
  player->SetListener(listener);
  player->Prepare();
  ASSERT_TRUE(WaitFor([&] { return source->Notification() != nullptr; }));
  source->Notification()->OnPrepared(OK);
  ASSERT_TRUE(WaitFor([&] { return listener->called.load(); }));
  State(PlayerState::kPlaying);
  EXPECT_EQ(listener->stop_result, INVALID_OPERATION);
}

TEST(PlayerStateMachineTest, MissingSourceAndCompletionRules) {
  int actions = 0;
  PlayerStateMachine machine({.act = [&](lifecycle::Action) { ++actions; },
                              .has_source = [] { return false; }});
  EXPECT_FALSE(machine.Process(lifecycle::Event::kPrepare));
  EXPECT_FALSE(machine.Process(lifecycle::Event::kStart));
  EXPECT_EQ(machine.Current(), PlayerState::kIdle);
  EXPECT_EQ(actions, 0);
}
}  // namespace
}  // namespace ave::player
