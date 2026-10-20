/*
 * gtk_window.cc
 * Copyright (C) 2022 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "gtk_window.h"

#include <gtk/gtk.h>
#include <atomic>
#include <memory>
#include <string>

#include "../../api/player.h"
#include "base/checks.h"
#include "base/logging.h"
#include "third_party/libyuv/include/libyuv/convert.h"
#include "third_party/libyuv/include/libyuv/convert_from.h"

namespace {

gboolean OnDestroyedCallback(GtkWidget* widget,
                             GdkEvent* /*event*/,
                             gpointer data) {
  reinterpret_cast<GtkWnd*>(data)->onDestroyed(widget);
  return FALSE;
}

gboolean OnKeyPressCallback(GtkWidget* widget,
                            GdkEventKey* key,
                            gpointer data) {
  reinterpret_cast<GtkWnd*>(data)->onKeyPress(widget, key);
  return false;
}

// void OnClickedCallback(GtkWidget* widget, gpointer data) {
//  reinterpret_cast<GtkWnd*>(data)->onClicked(widget);
//}

gboolean Redraw(gpointer data) {
  auto* wnd = reinterpret_cast<GtkWnd*>(data);
  wnd->onRedraw();
  return false;
}

gboolean Draw(GtkWidget* widget, cairo_t* cr, gpointer data) {
  auto* wnd = reinterpret_cast<GtkWnd*>(data);
  wnd->draw(widget, cr);
  return false;
}

gboolean QuitGtkMain(gpointer /*data*/) {
  gtk_main_quit();
  return G_SOURCE_REMOVE;
}
}  // namespace

GtkWnd::GtkWnd()
    : window_(nullptr),
      draw_area_(nullptr),
      video_render_(nullptr),
      width_(0),
      height_(0) {}

GtkWnd::~GtkWnd() = default;

bool GtkWnd::create() {
  window_ = gtk_window_new(GTK_WINDOW_TOPLEVEL);

  if (window_ != nullptr) {
    gtk_window_set_position(GTK_WINDOW(window_), GTK_WIN_POS_CENTER);
    gtk_window_set_default_size(GTK_WINDOW(window_), 640, 480);
    gtk_window_set_title(GTK_WINDOW(window_), "avplayer demo");
    g_signal_connect(G_OBJECT(window_), "delete-event",
                     G_CALLBACK(&OnDestroyedCallback), this);
    g_signal_connect(G_OBJECT(window_), "key-press-event",
                     G_CALLBACK(OnKeyPressCallback), this);

    gtk_widget_show(window_);
  }

  return window_ != nullptr;
}

void GtkWnd::addVideoRender() {
  AVE_LOG(LS_INFO) << "addVideoRender";
  gtk_container_set_border_width(GTK_CONTAINER(window_), 0);
  draw_area_ = gtk_drawing_area_new();
  gtk_container_add(GTK_CONTAINER(window_), draw_area_);
  g_signal_connect(G_OBJECT(draw_area_), "draw", G_CALLBACK(Draw), this);
  gtk_widget_show_all(window_);
  video_render_ = std::make_shared<GtkVideoRender>(this);
}

void GtkWnd::onDestroyed(GtkWidget* /*widget*/) {
  AVE_LOG(ave::LS_INFO) << "onDestroyed";
  gtk_main_quit();
}

void GtkWnd::onKeyPress(GtkWidget* /*widget*/, GdkEventKey* key) {
  AVE_LOG(ave::LS_INFO) << "onKeyPress, type:" << key->type;
}

void GtkWnd::onClicked(GtkWidget* widget) {}

void GtkWnd::onRedraw() {
  // AVE_LOG(ave::LS_INFO) << "GtkWnd::onRedraw called";

  if (video_render_ != nullptr && video_render_->image() != nullptr &&
      draw_area_ != nullptr) {
    width_ = video_render_->width();
    height_ = video_render_->height();
    if (!draw_buffer_) {
      draw_buffer_size_ = (width_ * height_ * 4) * 4;
      draw_buffer_.reset(new uint8_t[draw_buffer_size_]);
      gtk_widget_set_size_request(draw_area_, width_ * 2, height_ * 2);
    }

    const auto* image =
        reinterpret_cast<const uint32_t*>(video_render_->image());
    auto* scaled = reinterpret_cast<uint32_t*>(draw_buffer_.get());
    for (int r = 0; r < height_; ++r) {
      for (int c = 0; c < width_; ++c) {
        int x = c * 2;
        scaled[x] = scaled[x + 1] = image[c];
      }

      uint32_t* prev_line = scaled;
      scaled += width_ * 2;
      memcpy(scaled, prev_line, (width_ * 2) * 4);

      image += width_;
      scaled += width_ * 2;
    }

#if GTK_MAJOR_VERSION == 2
    gdk_draw_rgb_32_image(draw_area_->window,
                          draw_area_->style->fg_gc[GTK_STATE_NORMAL], 0, 0,
                          width_ * 2, height_ * 2, GDK_RGB_DITHER_MAX,
                          draw_buffer_.get(), (width_ * 2) * 4);
#else
    gtk_widget_queue_draw(draw_area_);
#endif
  }
}

void GtkWnd::draw(GtkWidget* /*widget*/, cairo_t* cr) {
#if GTK_MAJOR_VERSION != 2
  if (!draw_buffer_) {
    return;
  }
  // AVE_LOG(ave::LS_INFO) << "GtkWnd::draw, width: " << width_
  //                       << " height: " << height_;
  cairo_format_t format = CAIRO_FORMAT_RGB24;
  cairo_surface_t* surface = cairo_image_surface_create_for_data(
      draw_buffer_.get(), format, width_ * 2, height_ * 2,
      cairo_format_stride_for_width(format, width_ * 2));

  if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
    AVE_LOG(ave::LS_ERROR) << "Failed to create cairo surface";
    cairo_surface_destroy(surface);
    return;
  }

  cairo_set_source_surface(cr, surface, 0, 0);
  cairo_rectangle(cr, 0, 0, width_ * 2, height_ * 2);
  cairo_fill(cr);
  cairo_surface_destroy(surface);
#else
  RTC_NOTREACHED();
#endif
}

GtkWnd::GtkVideoRender::GtkVideoRender(GtkWnd* window)
    : gtkwnd_(window), image_(nullptr), width_(0), height_(0) {}

GtkWnd::GtkVideoRender::~GtkVideoRender() = default;

void GtkWnd::GtkVideoRender::OnFrame(const std::shared_ptr<MediaFrame>& frame) {
  auto* vinfo = frame->video_info();
  if (!vinfo || vinfo->width <= 0 || vinfo->height <= 0) {
    return;
  }

  static int frame_count = 0;
  if (frame_count++ < 3) {
    AVE_LOG(ave::LS_INFO) << "OnFrame: " << vinfo->width << "x" << vinfo->height
                          << " stride=" << vinfo->stride
                          << " size=" << frame->size();
    uint8_t* y = frame->data();
    uint8_t* u = frame->data() + vinfo->stride * vinfo->height;
    AVE_LOG(ave::LS_INFO) << "Y[0]=" << static_cast<int>(y[0])
                          << ", U[0]=" << static_cast<int>(u[0]);
  }

  int32_t width = vinfo->width;
  int32_t height = vinfo->height;
  // stride == width because the codec packs with alignment=1
  int32_t stride = vinfo->stride > 0 ? vinfo->stride : width;

  setSize(width, height);

  libyuv::I420ToARGB(frame->data(), stride, frame->data() + stride * height,
                     stride / 2, frame->data() + stride * height * 5 / 4,
                     stride / 2, image_.get(), width_ * 4, width, height);

  g_idle_add(Redraw, gtkwnd_);
}

void GtkWnd::GtkVideoRender::setSize(int width, int height) {
  if (width_ == width && height_ == height) {
    return;
  }

  width_ = width;
  height_ = height;
  image_.reset(new uint8_t[width * height * 4]);
}

// ─────────────────────────────────────────────────────────────────────────────
// GTK display mode entry point called from av_play.cc
// ─────────────────────────────────────────────────────────────────────────────

namespace ave {
namespace player {

class GtkExListener : public ave::player::Player::Listener {
 public:
  explicit GtkExListener(
      std::shared_ptr<ave::player::Player::Listener> listener)
      : listener_(std::move(listener)) {}

  void OnCompletion() override {
    AVE_LOG(base::LS_INFO) << "onCompletion";
    if (listener_) {
      listener_->OnCompletion();
    }
    g_idle_add(QuitGtkMain, nullptr);
  }
  void OnError(ave::status_t error) override {
    AVE_LOG(base::LS_ERROR) << "onError: " << error;
    failed_.store(true);
    if (listener_) {
      listener_->OnError(error);
    }
    g_idle_add(QuitGtkMain, nullptr);
  }

  void OnDataSourceSet(ave::status_t result) override {
    if (result != ave::OK) {
      OnError(result);
    }
  }

  bool failed() const { return failed_.load(); }

 private:
  std::shared_ptr<ave::player::Player::Listener> listener_;
  std::atomic_bool failed_{false};
};

}  // namespace player
}  // namespace ave

void gtk_main_avplay(const std::string& url,
                     std::shared_ptr<ave::player::Player> player,
                     std::shared_ptr<ave::player::Player::Listener> listener) {
  int fake_argc = 0;
  gtk_init(&fake_argc, nullptr);

  std::unique_ptr<GtkWnd> gtkWindow(std::make_unique<GtkWnd>());
  gtkWindow->create();

  auto gtk_listener = std::make_shared<ave::player::GtkExListener>(listener);
  AVE_CHECK(player->SetListener(gtk_listener) == ave::OK);
  AVE_CHECK(player->Init() == ave::OK);
  gtkWindow->addVideoRender();
  AVE_CHECK(player->SetVideoRender(gtkWindow->videoRender()) == ave::OK);
  AVE_CHECK(player->SetDataSource(url.c_str(), {}) == ave::OK);
  AVE_CHECK(player->Prepare() == ave::OK);
  AVE_CHECK(player->Start() == ave::OK);
  gtk_main();
  if (!gtk_listener->failed()) {
    player->StopSync();
  }
  player->Release();
  player.reset();
}
