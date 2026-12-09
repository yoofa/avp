#ifndef AVP_API_SUBTITLE_OUTPUT_H_
#define AVP_API_SUBTITLE_OUTPUT_H_
#include "media/subtitle/subtitle.h"

namespace ave::player {
struct SubtitleViewport {
  int width = 0, height = 0;
  // Displayed video bounds in viewport pixels. Crop can extend past the edges.
  float left = 0, top = 0, right = 0, bottom = 0;
  bool operator==(const SubtitleViewport&) const = default;
};
struct SubtitleCueGroup {
  int64_t position_us;
  uint64_t generation;
  uint64_t sequence;
  media::SubtitleCues cues;
  SubtitleViewport viewport;
};
class SubtitleOutput {
 public:
  virtual ~SubtitleOutput() = default;
  virtual void OnCues(std::shared_ptr<const SubtitleCueGroup> group) = 0;
};
}  // namespace ave::player
#endif
