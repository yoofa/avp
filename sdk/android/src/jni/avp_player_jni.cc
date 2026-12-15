/*
 * avp_player_jni.cc
 * Copyright (C) 2025 youfa <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "avp_player_jni.h"

#include <memory>
#include <string>
#include <unordered_map>

#include <android/native_window_jni.h>

#include <unistd.h>
#include <limits>
#include "base/android/jni/jni_string.h"
#include "base/android/jni/jvm.h"
#include "base/data_source/file_source.h"
#include "base/logging.h"
#include "java_http_provider_jni.h"
#include "jni_headers/avp/sdk/android/generated_avp_jni/AvpPlayer_jni.h"
#include "jni_headers/avp/sdk/android/generated_avp_jni/SubtitleCueGroup_jni.h"
#include "jni_headers/avp/sdk/android/generated_avp_jni/TrackInfo_jni.h"
#include "media/android/jni/video_frame_jni.h"
#include "media/audio/android/java_audio_device.h"
#include "media/foundation/media_frame.h"
#include "media/foundation/media_meta.h"
#include "third_party/jni_zero/jni_zero.h"

namespace ave {
namespace jni {

namespace {

// Convert native MediaType to Java track type constant
int MediaTypeToTrackType(media::MediaType type) {
  switch (type) {
    case media::MediaType::VIDEO:
      return 0;  // MEDIA_TRACK_TYPE_VIDEO
    case media::MediaType::AUDIO:
      return 1;  // MEDIA_TRACK_TYPE_AUDIO
    case media::MediaType::SUBTITLE:
      return 2;  // MEDIA_TRACK_TYPE_SUBTITLE
    case media::MediaType::TIMED_TEXT:
      return 3;  // MEDIA_TRACK_TYPE_TIMED_TEXT
    default:
      return -1;  // MEDIA_TRACK_TYPE_UNKNOWN
  }
}

}  // namespace

// --- AvpPlayerJni implementation ---

AvpPlayerJni::AvpPlayerJni(
    JNIEnv* env,
    const jni_zero::JavaRef<jobject>& j_player,
    const jni_zero::JavaRef<jobject>& j_audio_device,
    const jni_zero::JavaRef<jobject>& j_http_provider,
    jboolean sync_enabled,
    player::AudioPassthroughPolicy audio_passthrough_policy,
    jboolean aac_offload_adts_enabled,
    jboolean audio_only,
    player::TunnelPlaybackConfig tunnel_playback_config,
    jint audio_session_id,
    std::vector<std::string> preferred_subtitle_languages)
    : j_player_(env, j_player) {
  AVE_LOG(LS_VERBOSE) << "AvpPlayerJni::AvpPlayerJni created";

  // Create JavaAudioDevice from the Java AudioDevice object.
  player::Player::Builder builder;
  if (j_audio_device.obj()) {
    j_audio_device_.Reset(env, j_audio_device);
    java_audio_device_ =
        std::make_shared<media::android::JavaAudioDevice>(j_audio_device_);
    java_audio_device_->Init();
    builder.setAudioDevice(java_audio_device_);
    AVE_LOG(LS_VERBOSE) << "AvpPlayerJni: using JavaAudioDevice";
  }
  if (j_http_provider.obj()) {
    builder.setHttpProvider(
        std::make_shared<JavaHttpProvider>(env, j_http_provider));
    AVE_LOG(LS_VERBOSE) << "AvpPlayerJni: using JavaHttpProvider";
  }
  builder.setSyncEnabled(sync_enabled)
      .setAudioPassthroughPolicy(audio_passthrough_policy)
      .setAacOffloadAdtsEnabled(aac_offload_adts_enabled)
      .setTunnelPlaybackConfig(tunnel_playback_config)
      .setPreferredSubtitleLanguages(std::move(preferred_subtitle_languages))
      .setAudioSessionId(audio_session_id)
      .setAudioOnly(audio_only);

  player_ = builder.build();
  if (player_) {
    player_->Init();
    // Create a non-owning shared_ptr and store it as a member to keep
    // the strong reference alive. AvPlayer stores listener as weak_ptr,
    // so without this the weak_ptr would expire immediately.
    self_as_listener_ =
        std::shared_ptr<player::Player::Listener>(this, [](auto*) {});
    player_->SetListener(self_as_listener_);
    AVE_LOG(LS_VERBOSE) << "AvpPlayerJni: player initialized, listener set";
  } else {
    AVE_LOG(LS_ERROR) << "AvpPlayerJni: failed to create player";
  }
}

AvpPlayerJni::~AvpPlayerJni() {
  if (player_) {
    player_->Stop();
    player_->Reset();
  }
  // native_window_render_ shared_ptr destructor releases the ANativeWindow.
  native_window_render_.reset();
}

void AvpPlayerJni::SetDataSource(JNIEnv* /*env*/, const std::string& path) {
  if (!player_) {
    return;
  }
  std::unordered_map<std::string, std::string> headers;
  player_->SetDataSource(path.c_str(), headers);
}

void AvpPlayerJni::SetDataSourceFd(JNIEnv* /*env*/,
                                   jint fd,
                                   jlong offset,
                                   jlong length) {
  if (!player_) {
    return;
  }
  player_->SetDataSource(fd, offset, length);
}

void AvpPlayerJni::SetVideoRenderer(JNIEnv* /*env*/, jboolean has_renderer) {
  has_video_renderer_ = has_renderer;
  if (!player_) {
    return;
  }
  if (has_renderer) {
    player_->SetVideoRender(
        std::shared_ptr<media::VideoRender>(this, [](auto*) {}));
  } else {
    player_->SetVideoRender(nullptr);
  }
}

void AvpPlayerJni::SetSurface(JNIEnv* env,
                              const jni_zero::JavaRef<jobject>& surface) {
  AVE_LOG(LS_VERBOSE) << "AvpPlayerJni::SetSurface called";

  // Release existing surface render (decrements ANativeWindow ref count).
  native_window_render_.reset();

  if (surface.obj()) {
    ANativeWindow* window = ANativeWindow_fromSurface(env, surface.obj());
    if (window) {
      native_window_render_ =
          std::make_shared<media::AndroidNativeWindowRender>(window);
      // AndroidNativeWindowRender acquired its own reference; release ours.
      ANativeWindow_release(window);
      AVE_LOG(LS_VERBOSE) << "AvpPlayerJni::SetSurface: native_window_render="
                          << native_window_render_.get();
    }
  }

  if (!player_) {
    return;
  }

  if (native_window_render_) {
    player_->SetVideoRender(native_window_render_);
    AVE_LOG(LS_VERBOSE) << "AvpPlayerJni::SetSurface: video render set";
  } else {
    player_->SetVideoRender(nullptr);
    AVE_LOG(LS_VERBOSE) << "AvpPlayerJni::SetSurface: video render cleared";
  }
}

void AvpPlayerJni::Prepare(JNIEnv* /*env*/) {
  AVE_LOG(LS_VERBOSE) << "AvpPlayerJni::Prepare called";
  if (!player_) {
    return;
  }
  player_->Prepare();
}

void AvpPlayerJni::Start(JNIEnv* /*env*/) {
  AVE_LOG(LS_VERBOSE) << "AvpPlayerJni::Start called";
  if (!player_) {
    AVE_LOG(LS_ERROR) << "AvpPlayerJni::Start: player_ is null!";
    return;
  }
  player_->Start();
  AVE_LOG(LS_VERBOSE) << "AvpPlayerJni::Start: player_->Start() returned";
}

void AvpPlayerJni::Pause(JNIEnv* /*env*/) {
  if (!player_) {
    return;
  }
  player_->Pause();
}

void AvpPlayerJni::Resume(JNIEnv* /*env*/) {
  if (!player_) {
    return;
  }
  player_->Resume();
}

void AvpPlayerJni::Stop(JNIEnv* /*env*/) {
  if (!player_) {
    return;
  }
  player_->Stop();
}

void AvpPlayerJni::SeekTo(JNIEnv* /*env*/, jint msec, player::SeekMode mode) {
  if (!player_) {
    return;
  }
  player_->SeekTo(msec, mode);
}

void AvpPlayerJni::Reset(JNIEnv* /*env*/) {
  if (!player_) {
    return;
  }
  player_->Reset();
}

void AvpPlayerJni::Release(JNIEnv* /*env*/) {
  AVE_LOG(LS_VERBOSE) << "AvpPlayerJni::Release: begin";
  if (player_) {
    // 1. Synchronously stop: renders halted, decoders shut down.
    player_->StopSync();
    // 2. Join the player looper thread from THIS (JNI) thread. This prevents
    //    ~AvPlayer() from running on the looper thread and self-joining.
    player_->Release();
    AVE_LOG(LS_VERBOSE)
        << "AvpPlayerJni::Release: looper stopped, destroying player";
    // 3. Now safe to reset: ~AvPlayer() runs here on JNI thread; looper is
    //    already stopped so player_looper_->stop() in ~AvPlayer() is a no-op.
    player_.reset();
    AVE_LOG(LS_VERBOSE) << "AvpPlayerJni::Release: player destroyed";
  }
  self_as_listener_.reset();
  native_window_render_.reset();
  java_audio_device_.reset();
  j_audio_device_.Reset();
  j_player_.Reset();
  AVE_LOG(LS_INFO) << "AvpPlayerJni::Release: complete";
}

jint AvpPlayerJni::GetDuration(JNIEnv* /*env*/) {
  if (!player_) {
    return -1;
  }
  int msec = 0;
  if (player_->GetDuration(&msec) != ave::OK) {
    return -1;
  }
  return msec;
}

jint AvpPlayerJni::GetCurrentPosition(JNIEnv* /*env*/) {
  if (!player_) {
    return 0;
  }
  int msec = 0;
  player_->GetCurrentPosition(&msec);
  return msec;
}

jboolean AvpPlayerJni::IsPlaying(JNIEnv* /*env*/) {
  if (!player_) {
    return false;
  }
  return player_->IsPlaying();
}

jint AvpPlayerJni::GetVideoWidth(JNIEnv* /*env*/) {
  if (!player_) {
    return 0;
  }
  return player_->GetVideoWidth();
}

jint AvpPlayerJni::GetVideoHeight(JNIEnv* /*env*/) {
  if (!player_) {
    return 0;
  }
  return player_->GetVideoHeight();
}

void AvpPlayerJni::SetPlaybackRate(JNIEnv* /*env*/, jfloat rate) {
  if (!player_) {
    return;
  }
  player_->SetPlaybackRate(rate);
}

jfloat AvpPlayerJni::GetPlaybackRate(JNIEnv* /*env*/) {
  if (!player_) {
    return 1.0f;
  }
  return player_->GetPlaybackRate();
}

void AvpPlayerJni::SetVolume(JNIEnv* /*env*/,
                             jfloat left_volume,
                             jfloat right_volume) {
  if (!player_) {
    return;
  }
  player_->SetVolume(left_volume, right_volume);
}

namespace {
class JavaSubtitleOutput final : public player::SubtitleOutput {
 public:
  JavaSubtitleOutput(const jni_zero::JavaRef<jobject>& player,
                     jlong registration)
      : player_(player), registration_(registration) {}
  void OnCues(std::shared_ptr<const player::SubtitleCueGroup> group) override {
    JNIEnv* env = AttachCurrentThreadIfNeeded();
    auto java = Java_SubtitleCueGroup_Constructor(
        env, group->position_us, static_cast<jlong>(group->generation),
        static_cast<jlong>(group->sequence), group->viewport.width,
        group->viewport.height, group->viewport.left, group->viewport.top,
        group->viewport.right, group->viewport.bottom);
    for (const auto& cue : group->cues) {
      auto layout = cue->layout.value_or(
          media::SubtitleLayout{.x = std::numeric_limits<float>::quiet_NaN(),
                                .y = 0,
                                .width = 1,
                                .height = 1});
      if (const auto* text = std::get_if<std::string>(&cue->content)) {
        std::vector<int32_t> spans;
        spans.reserve(cue->styles.size() * 5);
        for (const auto& style : cue->styles) {
          const int32_t flags = style.flags | (style.foreground ? 8 : 0) |
                                (style.background ? 16 : 0);
          spans.insert(spans.end(),
                       {static_cast<int32_t>(style.start),
                        static_cast<int32_t>(style.end), flags,
                        static_cast<int32_t>(style.foreground.value_or(0)),
                        static_cast<int32_t>(style.background.value_or(0))});
        }
        Java_SubtitleCueGroup_addText(
            env, java, *text, spans, layout.x, layout.y, layout.width,
            layout.height,
            layout.space == media::SubtitleLayout::Space::kViewport,
            static_cast<float>(layout.horizontal) * 0.5f,
            static_cast<float>(layout.vertical) * 0.5f, layout.canvas_width,
            layout.canvas_height);
      } else {
        const auto& bm = std::get<media::SubtitleBitmap>(cue->content);
        if (bm.width <= 0 || bm.height <= 0 || bm.width > 8192 ||
            bm.height > 8192 || bm.stride < bm.width * 4 ||
            static_cast<uint64_t>(bm.stride) *
                    static_cast<unsigned>(bm.height) >
                bm.pixels.size()) {
          continue;
        }
        std::vector<int32_t> colors;
        colors.reserve(static_cast<size_t>(bm.width) * bm.height);
        for (int y = 0; y < bm.height; ++y) {
          for (int x = 0; x < bm.width; ++x) {
            const auto* pixel =
                bm.pixels.data() + static_cast<size_t>(y) * bm.stride + x * 4;
            colors.push_back(static_cast<int32_t>(
                (uint32_t{pixel[3]} << 24) | (uint32_t{pixel[0]} << 16) |
                (uint32_t{pixel[1]} << 8) | pixel[2]));
          }
        }
        Java_SubtitleCueGroup_addBitmap(
            env, java, colors, bm.width, bm.height, layout.x, layout.y,
            layout.width, layout.height,
            layout.space == media::SubtitleLayout::Space::kViewport,
            static_cast<float>(layout.horizontal) * 0.5f,
            static_cast<float>(layout.vertical) * 0.5f, layout.canvas_width,
            layout.canvas_height);
      }
    }
    Java_AvpPlayer_onNativeCues(env, player_, registration_, java);
  }

 private:
  jni_zero::ScopedJavaGlobalRef<jobject> player_;
  jlong registration_;
};
}  // namespace
void AvpPlayerJni::SetSubtitleOutput(JNIEnv*, jlong token) {
  if (player_) {
    player_->SetSubtitleOutput(
        token ? std::make_shared<JavaSubtitleOutput>(j_player_, token)
              : nullptr);
  }
}
jint AvpPlayerJni::AddSubtitleSource(JNIEnv*,
                                     const std::string& name,
                                     jint fd,
                                     jlong offset,
                                     jlong length,
                                     jint companion_fd,
                                     jlong companion_offset,
                                     jlong companion_length) {
  if (!player_) {
    return INVALID_OPERATION;
  }
  const auto open = [](jint descriptor, jlong start,
                       jlong size) -> std::shared_ptr<base::DataSource> {
    if (descriptor < 0 || start < 0 || size < -1) {
      return nullptr;
    }
    const int copy = dup(descriptor);
    return copy < 0 ? nullptr
                    : std::make_shared<base::FileSource>(
                          copy, start, size < 0 ? INT64_MAX - start : size);
  };
  auto data = open(fd, offset, length);
  auto companion = open(companion_fd, companion_offset, companion_length);
  if ((fd >= 0 && !data) || (companion_fd >= 0 && (!data || !companion))) {
    return BAD_VALUE;
  }
  return player_->AddSubtitleSource(name, std::move(data),
                                    std::move(companion));
}
jint AvpPlayerJni::RemoveSubtitleSource(JNIEnv*, jint id) {
  return player_ ? player_->RemoveSubtitleSource(id) : INVALID_OPERATION;
}
jint AvpPlayerJni::SetSubtitleViewport(JNIEnv*,
                                       jint w,
                                       jint h,
                                       jfloat l,
                                       jfloat t,
                                       jfloat r,
                                       jfloat b) {
  return player_ ? player_->SetSubtitleViewport({.width = w,
                                                 .height = h,
                                                 .left = l,
                                                 .top = t,
                                                 .right = r,
                                                 .bottom = b})
                 : INVALID_OPERATION;
}
jint AvpPlayerJni::SetSubtitleDelay(JNIEnv*, jlong delay) {
  return player_ ? player_->SetSubtitleDelay(delay) : INVALID_OPERATION;
}
void AvpPlayerJni::OnSubtitleTracksChanged() {
  Java_AvpPlayer_onNativeSubtitleTrack(AttachCurrentThreadIfNeeded(), j_player_,
                                       -1, OK);
}
void AvpPlayerJni::OnSubtitleError(int32_t id, status_t status) {
  Java_AvpPlayer_onNativeSubtitleTrack(AttachCurrentThreadIfNeeded(), j_player_,
                                       id, status);
}

jint AvpPlayerJni::GetTrackCount(JNIEnv* /*env*/) {
  if (!player_) {
    return 0;
  }
  return static_cast<jint>(player_->GetTrackCount());
}

jni_zero::ScopedJavaLocalRef<jobject> AvpPlayerJni::GetTrackInfo(JNIEnv* env,
                                                                 jint index) {
  if (!player_) {
    return {};
  }

  bool selected = false;
  int32_t id = -1;
  auto meta = player_->GetTrackInfo(static_cast<size_t>(index), &selected, &id);
  if (!meta) {
    return {};
  }

  int track_type = MediaTypeToTrackType(meta->stream_type());
  auto j_track_info = Java_TrackInfo_Constructor(env, track_type, id);

  if (j_track_info.obj()) {
    Java_TrackInfo_setSelected(env, j_track_info, selected);
    const auto& track = *meta->track_info();
    const auto& description = track.description;
    Java_TrackInfo_setDescription(
        env, j_track_info, description.title, description.language,
        description.handler_name, description.codec_tag,
        static_cast<jint>(description.disposition), meta->bitrate());
    const std::string& mime = meta->mime();
    if (!mime.empty()) {
      Java_TrackInfo_setMimeType(env, j_track_info, mime);
    }
    if (meta->stream_type() == media::MediaType::VIDEO) {
      const auto [num, den] = meta->frame_rate();
      Java_TrackInfo_setVideoFormat(env, j_track_info, meta->width(),
                                    meta->height(),
                                    static_cast<double>(num) / den);
    } else if (meta->stream_type() == media::MediaType::AUDIO) {
      const auto channels = track.audio().channel_count;
      Java_TrackInfo_setAudioFormat(
          env, j_track_info, static_cast<jint>(meta->sample_rate()),
          channels > 0
              ? channels
              : media::ChannelLayoutToChannelCount(meta->channel_layout()));
    }
  }

  return j_track_info;
}

jint AvpPlayerJni::SelectTrack(JNIEnv* /*env*/, jint index, jboolean select) {
  if (!player_) {
    return INVALID_OPERATION;
  }
  return player_->SelectTrack(static_cast<size_t>(index), select);
}

// --- Player::Listener callbacks ---

void AvpPlayerJni::OnPrepared(status_t err) {
  AVE_LOG(LS_INFO) << "AvpPlayerJni::OnPrepared: err=" << err;
  JNIEnv* env = AttachCurrentThreadIfNeeded();
  if (!env) {
    AVE_LOG(LS_ERROR) << "AvpPlayerJni::OnPrepared: failed to attach thread";
    return;
  }
  AVE_LOG(LS_VERBOSE) << "AvpPlayerJni::OnPrepared: calling Java callback"
                      << ", j_player_.obj()=" << j_player_.obj();
  Java_AvpPlayer_onNativePrepared(env, j_player_, static_cast<int>(err));
  AVE_LOG(LS_VERBOSE) << "AvpPlayerJni::OnPrepared: Java callback returned";
}

void AvpPlayerJni::OnCompletion() {
  AVE_LOG(LS_INFO) << "AvpPlayerJni::OnCompletion";
  JNIEnv* env = AttachCurrentThreadIfNeeded();
  Java_AvpPlayer_onNativeCompletion(env, j_player_);
}

void AvpPlayerJni::OnError(status_t error) {
  AVE_LOG(LS_ERROR) << "AvpPlayerJni::OnError: " << error;
  JNIEnv* env = AttachCurrentThreadIfNeeded();
  Java_AvpPlayer_onNativeError(env, j_player_, static_cast<int>(error));
}

void AvpPlayerJni::OnSeekComplete() {
  JNIEnv* env = AttachCurrentThreadIfNeeded();
  Java_AvpPlayer_onNativeSeekComplete(env, j_player_);
}

void AvpPlayerJni::OnBufferingUpdate(int percent) {
  AVE_LOG(LS_VERBOSE) << "AvpPlayerJni::OnBufferingUpdate: " << percent;
  JNIEnv* env = AttachCurrentThreadIfNeeded();
  Java_AvpPlayer_onNativeBufferingUpdate(env, j_player_, percent);
}

void AvpPlayerJni::OnVideoSizeChanged(int width, int height) {
  AVE_LOG(LS_VERBOSE) << "AvpPlayerJni::OnVideoSizeChanged: " << width << "x"
                      << height;
  JNIEnv* env = AttachCurrentThreadIfNeeded();
  Java_AvpPlayer_onNativeVideoSizeChanged(env, j_player_, width, height);
}

void AvpPlayerJni::OnInfo(int what, int extra) {
  AVE_LOG(LS_INFO) << "AvpPlayerJni::OnInfo: what=" << what
                   << ", extra=" << extra;
  JNIEnv* env = AttachCurrentThreadIfNeeded();
  Java_AvpPlayer_onNativeInfo(env, j_player_, what, extra);
}

void AvpPlayerJni::OnFrame(const std::shared_ptr<media::MediaFrame>& frame) {
  // This path is only reached when SetVideoRenderer() sets AvpPlayerJni as
  // the video render (no surface). Delegate to Java via VideoRenderer callback.
  if (!frame || !has_video_renderer_) {
    return;
  }

  auto* vinfo = frame->video_info();
  if (!vinfo || !frame->data()) {
    return;
  }

  JNIEnv* env = AttachCurrentThreadIfNeeded();
  int width = vinfo->width;
  int height = vinfo->height;
  int stride = vinfo->stride > 0 ? vinfo->stride : width;
  int64_t timestamp_us = vinfo->pts.IsFinite() ? vinfo->pts.us() : 0;

  auto j_frame =
      media::jni::CreateJavaVideoFrame(env, width, height, stride, timestamp_us,
                                       0, frame->data(), frame->size());
  if (j_frame.obj()) {
    Java_AvpPlayer_onNativeVideoFrame(env, j_player_, j_frame);
  }
}

// Called by jni_zero auto-generated JNI_AvpPlayer_Init dispatch
static jlong JNI_AvpPlayer_Init(
    JNIEnv* env,
    const jni_zero::JavaRef<jobject>& caller,
    const jni_zero::JavaRef<jobject>& audioDevice,
    const jni_zero::JavaRef<jobject>& httpProvider,
    jboolean syncEnabled,
    player::AudioPassthroughPolicy audioPassthroughPolicy,
    jboolean aacOffloadAdtsEnabled,
    jboolean audioOnly,
    player::TunnelPlaybackConfig tunnelPlaybackConfig,
    jint audioSessionId,
    std::vector<std::string>& preferredSubtitleLanguages) {
  auto* player =
      new AvpPlayerJni(env, caller, audioDevice, httpProvider, syncEnabled,
                       audioPassthroughPolicy, aacOffloadAdtsEnabled, audioOnly,
                       tunnelPlaybackConfig, audioSessionId,
                       std::move(preferredSubtitleLanguages));
  return reinterpret_cast<jlong>(player);
}

}  // namespace jni
}  // namespace ave
