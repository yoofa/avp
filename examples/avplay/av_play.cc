/*
 * av_play.cc
 * Copyright (C) 2021 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_play.h"

#include <getopt.h>
#include <strings.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>

#include "../../api/player.h"
#include "base/checks.h"
#include "base/logging.h"
#include "file_sink.h"

#if defined(AVE_LINUX) && !defined(AVE_ANDROID)
#include "base/net/http/curl_http_provider.h"
#endif

using ave::player::Player;
using ave::player::YuvFileVideoRender;

void printHelp(int exit_code = 1) {
  std::cout
      << "Usage: avplay [options] <file-or-url>\n"
         "  -f/--file <input>  : local path or URL\n"
         "  -u/--url <url>     : file://, HTTP(S), or RTSP URL\n"
         "  -o/--output <base> : write video to <base>.yuv, play audio via\n"
         "                       ALSA/PulseAudio (no display needed)\n"
         "  -d/--duration <s> : headless timeout in seconds (default: 40)\n"
         "  -h/--help\n";
  exit(exit_code);
}

class ExListener : public Player::Listener {
 public:
  ExListener() = default;
  ~ExListener() override = default;
  void OnCompletion() override {
    std::cout << "onCompletion" << std::endl;
    SignalTerminal(false);
  }
  void OnError(ave::status_t error) override {
    std::cout << "onError: " << error << std::endl;
    SignalTerminal(true);
  }

  void OnDataSourceSet(ave::status_t result) override {
    if (result != ave::OK) {
      OnError(result);
    }
  }

  bool WaitForTerminal(std::chrono::seconds timeout) {
    std::unique_lock lock(mutex_);
    return terminal_cv_.wait_for(lock, timeout, [this] { return terminal_; });
  }

  bool failed() const {
    std::scoped_lock lock(mutex_);
    return failed_;
  }

 private:
  void SignalTerminal(bool failed) {
    {
      std::scoped_lock lock(mutex_);
      terminal_ = true;
      failed_ = failed;
    }
    terminal_cv_.notify_all();
  }

  mutable std::mutex mutex_;
  std::condition_variable terminal_cv_;
  bool terminal_ = false;
  bool failed_ = false;
};

int main(int argc, char* argv[]) {
  std::string input;
  std::string output_base;
  int duration_s = 0;

  while (true) {
    static const std::array<struct option, 6> long_options = {
        {{.name = "help", .has_arg = no_argument, .flag = nullptr, .val = 'h'},
         {.name = "file",
          .has_arg = required_argument,
          .flag = nullptr,
          .val = 'f'},
         {.name = "url",
          .has_arg = required_argument,
          .flag = nullptr,
          .val = 'u'},
         {.name = "output",
          .has_arg = required_argument,
          .flag = nullptr,
          .val = 'o'},
         {.name = "duration",
          .has_arg = required_argument,
          .flag = nullptr,
          .val = 'd'},
         {.name = nullptr, .has_arg = 0, .flag = nullptr, .val = 0}}};

    const int choice =
        getopt_long(argc, argv, "hf:u:o:d:", long_options.data(), nullptr);
    if (choice == -1) {
      break;
    }
    switch (choice) {
      case 'f':
      case 'u':
        if (!input.empty()) {
          printHelp();
        }
        input = optarg;
        break;
      case 'o':
        output_base = std::string(optarg);
        break;
      case 'd':
        duration_s = std::atoi(optarg);
        break;
      case 'h':
        printHelp(0);
        break;
      case '?':
      default:
        printHelp();
        break;
    }
  }

  if (input.empty() && optind < argc) {
    input = argv[optind++];
  }
  if (input.empty() || optind != argc) {
    printHelp();
  }

  ave::base::LogMessage::LogToDebug(ave::base::LogSeverity::LS_INFO);

  const bool is_http = strncasecmp(input.c_str(), "http://", 7) == 0 ||
                       strncasecmp(input.c_str(), "https://", 8) == 0;
  const std::string url =
      input.find("://") == std::string::npos ? "file://" + input : input;
  Player::Builder builder;
  if (is_http) {
#if defined(AVE_LINUX) && !defined(AVE_ANDROID)
    builder.setHttpProvider(
        std::make_shared<ave::base::net::CurlHttpProvider>());
#else
    std::cerr << "HTTP(S) playback is supported by the Linux avplay build."
              << std::endl;
    return 1;
#endif
  }

  std::shared_ptr<ExListener> listener(std::make_shared<ExListener>());

  bool headless = !output_base.empty();

  if (headless) {
    // ── File-video + ALSA-audio mode ─────────────────────────────────────────
    // Video is written to a YUV file; audio plays through ALSA/PulseAudio.
    // A/V sync is enabled (audio hardware provides the real-time reference).
    std::string yuv_path = output_base + ".yuv";
    std::cout << "Video-to-file mode: writing video to " << yuv_path
              << ", audio via ALSA/PulseAudio" << std::endl;

    auto video_render = std::make_shared<YuvFileVideoRender>(yuv_path);

    // Use default system audio device (ALSA or PulseAudio).
    std::shared_ptr<Player> player = builder.build();

    AVE_CHECK(player->SetListener(listener) == ave::OK);
    AVE_CHECK(player->Init() == ave::OK);
    AVE_CHECK(player->SetVideoRender(video_render) == ave::OK);
    AVE_CHECK(player->SetDataSource(url.c_str(), {}) == ave::OK);
    AVE_CHECK(player->Prepare() == ave::OK);
    AVE_CHECK(player->Start() == ave::OK);

    int wait_s = (duration_s > 0) ? duration_s : 40;
    std::cout << "Playing for up to " << wait_s << "s ..." << std::endl;
    const bool reached_terminal =
        listener->WaitForTerminal(std::chrono::seconds(wait_s));
    if (!reached_terminal) {
      std::cout << "Playback duration reached" << std::endl;
    }

    if (!listener->failed()) {
      player->StopSync();
    }
    player->Release();
    player.reset();

    std::cout << "Video frames written: " << video_render->frames_written()
              << " (" << video_render->width() << "x" << video_render->height()
              << ")" << std::endl;

    return listener->failed() ? 1 : 0;

  } else {
    // ── GTK display mode ─────────────────────────────────────────────────────
#if defined(AVE_LINUX) && !defined(AVE_ANDROID)
    // Late-include GTK only in display mode to avoid compile dependency issues
    // in headless mode. We rely on the gtk_window library being linked.
    extern void gtk_main_avplay(const std::string& url,
                                std::shared_ptr<Player> player,
                                std::shared_ptr<Player::Listener> listener);
    gtk_main_avplay(url, builder.build(), listener);
    return listener->failed() ? 1 : 0;
#else
    std::cerr << "Display mode not supported. Use -o for headless output."
              << std::endl;
    return 1;
#endif
  }
}
