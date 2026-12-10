#ifndef AVP_CORE_AVP_SUBTITLE_DECODER_H_
#define AVP_CORE_AVP_SUBTITLE_DECODER_H_

#include <atomic>
#include <functional>
#include <map>
#include "../api/player.h"
#include "base/task_util/task_runner.h"
#include "base/task_util/task_runner_factory.h"
#include "media/foundation/message.h"
#include "media/subtitle/ass_subtitle.h"
#include "media/subtitle/cea_caption.h"
#include "media/subtitle/dvb_subtitle.h"
#include "media/subtitle/pgs.h"
#include "media/subtitle/vobsub.h"

namespace ave::player {
class AVPSubtitleDecoder {
 public:
  // All track, decoder and output mutations run on the player's looper.
  // Worker jobs retain their input and a reply message only.
  struct Playback {
    std::shared_ptr<media::Handler> target;
    std::shared_ptr<ContentSource> source;
    PlayerState state;
    bool clearing, seeking, advancing;
    int64_t position_us;
    float rate;
    std::shared_ptr<Player::Listener> listener;
  };
  static constexpr int32_t kExternalTrackBase = 1 << 28;
  enum Event : uint32_t {
    kSubtitleAdd = 'sAdd',
    kSubtitleLoaded,
    kSubtitleRemove,
    kSubtitleOutput,
    kSubtitleViewport,
    kSubtitleDelay,
    kSubtitleTick,
    kSubtitleBitmap
  };
  static bool Handles(uint32_t what) {
    return what >= kSubtitleAdd && what <= kSubtitleBitmap;
  }

  AVPSubtitleDecoder(
      base::TaskRunnerFactory& workers,
      std::shared_ptr<HTTPProvider> http,
      std::function<Playback()> playback,
      std::function<status_t(const std::shared_ptr<media::Message>&)> submit,
      std::function<void()> refresh,
      std::vector<std::string> preferred_languages)
      : workers_(workers),
        http_provider_(std::move(http)),
        playback_(std::move(playback)),
        submit_(std::move(submit)),
        refresh_(std::move(refresh)),
        preferred_languages_(std::move(preferred_languages)) {}
  int32_t AddSubtitleSource(std::string name,
                            std::shared_ptr<DataSource> data,
                            std::shared_ptr<DataSource> companion);
  status_t RemoveSubtitleSource(int32_t id);
  status_t SetSubtitleOutput(std::shared_ptr<SubtitleOutput> output);
  status_t SetSubtitleViewport(SubtitleViewport viewport);
  status_t SetSubtitleDelay(int64_t delay);
  void HandleSubtitle(const std::shared_ptr<media::Message>& msg);
  void ReadEmbeddedSubtitles();
  void ClearSubtitles();
  void OnSeek();
  void Shutdown() {
    subtitle_worker_.reset();
    subtitle_output_.reset();
  }
  void OnClockChanged(bool force = false) {
    if (selected_subtitle_ >= 0) {
      UpdateSubtitles(force);
    }
  }
  int32_t Selected() const { return selected_subtitle_; }
  bool HasTracks() const { return !subtitle_tracks_.empty(); }
  bool HasExternalTracks() const;
  bool HasOutput() const { return subtitle_output_ != nullptr; }
  void ForEachExternalTrack(
      const std::function<void(int32_t,
                               const std::shared_ptr<media::MediaMeta>&)>&
          visit) const;
  static bool SupportsEmbedded(media::CodecId codec);
  void SelectDefaultTrack();
  status_t SelectTrack(int32_t id, bool select, bool notify = true);

 private:
  void UpdateSubtitles(bool force = false);
  void EnsureWorker();
  base::TaskRunnerFactory& workers_;
  std::shared_ptr<HTTPProvider> http_provider_;
  std::function<Playback()> playback_;
  std::function<status_t(const std::shared_ptr<media::Message>&)> submit_;
  std::function<void()> refresh_;
  const std::vector<std::string> preferred_languages_;
  struct SubtitleTrack {
    std::shared_ptr<media::MediaMeta> meta;
    std::shared_ptr<media::SubtitleTimeline> timeline;
    std::shared_ptr<media::PgsSource> pgs;
    std::shared_ptr<media::CeaCaption> cea;
    std::shared_ptr<media::DvbSubtitle> dvb;
    std::shared_ptr<media::TeletextSubtitle> teletext;
    std::shared_ptr<media::AssSubtitle> ass;
    std::shared_ptr<media::VobSub> vobsub;
    std::shared_ptr<std::atomic<bool>> cancelled;
    int64_t file_size = 0;
    bool Ready() const {
      return timeline || pgs || ass || vobsub || cea || dvb || teletext;
    }
  };
  std::atomic<int32_t> next_subtitle_id_{kExternalTrackBase};
  std::map<int32_t, SubtitleTrack> subtitle_tracks_;
  void SelectSubtitle(int32_t id);
  void ResolveBitmap(int32_t id, int64_t display);
  int32_t pending_subtitle_ = -1;
  std::pair<int32_t, int64_t> bitmap_request_{-1, -1}, bitmap_cached_{-1, -1};
  media::SubtitleCues bitmap_cues_;
  int32_t selected_subtitle_ = -1;
  std::shared_ptr<SubtitleOutput> subtitle_output_;
  std::shared_ptr<const SubtitleCueGroup> last_cues_;
  int64_t subtitle_task_ = 0;
  uint64_t subtitle_generation_ = 0, subtitle_sequence_ = 0;
  SubtitleViewport subtitle_viewport_;
  int64_t subtitle_delay_us_ = 0;
  std::unique_ptr<base::TaskRunner> subtitle_worker_;
};
}  // namespace ave::player
#endif
