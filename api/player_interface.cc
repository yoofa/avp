/* Copyright (C) 2026 youfa.song <vsyfar@gmail.com> */

#include "player_interface.h"

namespace ave::player {

const char* SeekModeToString(SeekMode mode) {
  switch (mode) {
    case SEEK_PREVIOUS_SYNC:
      return "SEEK_PREVIOUS_SYNC";
    case SEEK_NEXT_SYNC:
      return "SEEK_NEXT_SYNC";
    case SEEK_CLOSEST_SYNC:
      return "SEEK_CLOSEST_SYNC";
    case SEEK_CLOSEST:
      return "SEEK_CLOSEST";
    case SEEK_FRAME_INDEX:
      return "SEEK_FRAME_INDEX";
    case NONBLOCKING:
      return "NONBLOCKING";
    default:
      return "UNKNOWN";
  }
}

}  // namespace ave::player
