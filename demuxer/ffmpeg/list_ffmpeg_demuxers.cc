#include <cstdio>

extern "C" {
#include "third_party/ffmpeg/libavformat/avformat.h"
}

int main() {
  std::puts("Demuxer (including aliases)\tDescription");
  void* cursor = nullptr;
  while (const AVInputFormat* format = av_demuxer_iterate(&cursor)) {
    std::printf("%s\t%s\n", format->name,
                format->long_name ? format->long_name : "");
  }
  return 0;
}
