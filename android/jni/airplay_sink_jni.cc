/*
 * airplay_sink_jni.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/android/jni/airplay_sink_jni.h"

#include <android/native_window_jni.h>
#include <jni.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>

#include "av_cast/airplay/airplay_config.h"
#include "av_cast/airplay/airplay_observer.h"
#include "av_cast/airplay/airplay_sink.h"
#include "av_cast/android/jni/cast_io_thread.h"
#include "base/android/jni/jni_string.h"
#include "base/android/jni/jvm.h"
#include "base/errors.h"
#include "base/logging.h"
#include "jni_headers/av_cast/android/generated_airplay_jni/AirPlaySink_jni.h"
#include "media/audio/audio_device.h"
#include "media/codec/android/android_native_window_render.h"
#include "media/codec/default_codec_factory.h"
#include "third_party/jni_zero/jni_zero.h"

namespace ave {
namespace jni {

namespace {

using ave::cast::airplay::AirPlayClientInfo;
using ave::cast::airplay::AirPlayConfig;
using ave::cast::airplay::AirPlayMediaStats;
using ave::cast::airplay::AirPlayObserver;
using ave::cast::airplay::AirPlaySink;
using ave::cast::airplay::AirPlaySinkState;
using ave::cast::airplay::AirPlaySinkStateToString;
using ave::cast::airplay::kDefaultAirPlayPort;

class AirPlaySinkJniHolder final : public AirPlayObserver {
 public:
  AirPlaySinkJniHolder(JNIEnv* env,
                       const jni_zero::JavaRef<jobject>& j_sink,
                       const std::string& device_name,
                       int server_port,
                       bool support_hevc)
      : j_sink_(env, j_sink) {
    if (!device_name.empty()) {
      config_.device_name = device_name;
    }
    config_.server_port = (server_port >= 0 && server_port <= 65535)
                              ? static_cast<uint16_t>(server_port)
                              : kDefaultAirPlayPort;
    config_.support_hevc = support_hevc;
    config_.enable_mdns = true;
    config_.io_thread = GetSharedCastIoThread();
    config_.mdns_manager = GetSharedCastMdnsManager();
    config_.codec_factory = std::make_shared<media::DefaultCodecFactory>();
    config_.freerun = true;

    auto audio_device = media::AudioDevice::CreateAudioDevice();
    if (audio_device && audio_device->Init() == OK) {
      config_.audio_device = std::move(audio_device);
    } else {
      AVE_LOG(LS_WARNING)
          << "AirPlaySinkJniHolder: AudioDevice init failed; audio disabled";
    }

    sink_ = std::make_unique<AirPlaySink>();
    sink_->SetObserver(this);
  }

  ~AirPlaySinkJniHolder() override {
    if (sink_) {
      sink_->SetObserver(nullptr);
      sink_->Shutdown();
      sink_.reset();
    }
    std::scoped_lock lock(render_mutex_);
    current_render_.reset();
  }

  status_t Initialize() { return sink_->Initialize(config_); }

  AirPlaySink* sink() { return sink_.get(); }

  void SetNativeWindow(ANativeWindow* window) {
    std::shared_ptr<media::AndroidNativeWindowRender> next_render;
    {
      std::scoped_lock lock(render_mutex_);
      if (!window) {
        if (!current_render_) {
          return;
        }
        current_render_.reset();
      } else {
        if (current_render_ &&
            current_render_->android_native_window() == window) {
          return;
        }
        next_render =
            std::make_shared<media::AndroidNativeWindowRender>(window);
        current_render_ = next_render;
      }
      config_.video_render = next_render;
    }
    if (sink_) {
      sink_->SetVideoRender(std::move(next_render));
    }
  }

  void SetFreerun(bool freerun) {
    config_.freerun = freerun;
    if (sink_) {
      sink_->SetFreerun(freerun);
    }
  }

  void OnStateChanged(AirPlaySinkState state) override {
    JNIEnv* env = AttachCurrentThreadIfNeeded();
    if (!env) {
      return;
    }
    Java_AirPlaySink_onNativeStateChanged(
        env, j_sink_, std::string(AirPlaySinkStateToString(state)));
  }

  void OnClientConnected(const AirPlayClientInfo& client) override {
    JNIEnv* env = AttachCurrentThreadIfNeeded();
    if (!env) {
      return;
    }
    Java_AirPlaySink_onNativeClientConnected(env, j_sink_, client.name,
                                             client.model, client.remote_ip);
  }

  void OnClientDisconnected(const AirPlayClientInfo& client) override {
    JNIEnv* env = AttachCurrentThreadIfNeeded();
    if (!env) {
      return;
    }
    Java_AirPlaySink_onNativeClientDisconnected(env, j_sink_, client.name,
                                                client.remote_ip);
  }

  void OnVideoFormatChanged(int width,
                            int height,
                            const std::string& mime) override {
    JNIEnv* env = AttachCurrentThreadIfNeeded();
    if (!env) {
      return;
    }
    Java_AirPlaySink_onNativeVideoFormatChanged(
        env, j_sink_, static_cast<jint>(width), static_cast<jint>(height),
        mime);
  }

  void OnAudioVolumeChanged(float volume_db) override {
    JNIEnv* env = AttachCurrentThreadIfNeeded();
    if (!env) {
      return;
    }
    Java_AirPlaySink_onNativeAudioVolumeChanged(env, j_sink_,
                                                static_cast<jfloat>(volume_db));
  }

  void OnError(status_t error, const std::string& detail) override {
    JNIEnv* env = AttachCurrentThreadIfNeeded();
    if (!env) {
      return;
    }
    Java_AirPlaySink_onNativeError(env, j_sink_, static_cast<jint>(error),
                                   detail);
  }

 private:
  jni_zero::ScopedJavaGlobalRef<jobject> j_sink_;
  AirPlayConfig config_;
  std::unique_ptr<AirPlaySink> sink_;
  std::mutex render_mutex_;
  std::shared_ptr<media::AndroidNativeWindowRender> current_render_;
};

AirPlaySinkJniHolder* FromHandle(jlong handle) {
  return reinterpret_cast<AirPlaySinkJniHolder*>(handle);
}

}  // namespace

static jlong JNI_AirPlaySink_Create(JNIEnv* env,
                                    const jni_zero::JavaRef<jobject>& caller,
                                    std::string& deviceName,
                                    jint serverPort,
                                    jboolean supportHevc) {
  auto* holder = new AirPlaySinkJniHolder(env, caller, deviceName, serverPort,
                                          supportHevc != JNI_FALSE);
  return reinterpret_cast<jlong>(holder);
}

static jint JNI_AirPlaySink_Initialize(JNIEnv* /*env*/, jlong handle) {
  auto* holder = FromHandle(handle);
  return holder ? static_cast<jint>(holder->Initialize())
                : static_cast<jint>(NO_INIT);
}

static jint JNI_AirPlaySink_Start(JNIEnv* /*env*/, jlong handle) {
  auto* holder = FromHandle(handle);
  return holder ? static_cast<jint>(holder->sink()->Start())
                : static_cast<jint>(NO_INIT);
}

static jint JNI_AirPlaySink_Stop(JNIEnv* /*env*/, jlong handle) {
  auto* holder = FromHandle(handle);
  if (!holder) {
    return static_cast<jint>(NO_INIT);
  }
  holder->sink()->Stop();
  return static_cast<jint>(OK);
}

static jint JNI_AirPlaySink_Disconnect(JNIEnv* /*env*/, jlong handle) {
  auto* holder = FromHandle(handle);
  if (!holder) {
    return static_cast<jint>(NO_INIT);
  }
  holder->sink()->Disconnect();
  return static_cast<jint>(OK);
}

static jint JNI_AirPlaySink_GetServerPort(JNIEnv* /*env*/, jlong handle) {
  auto* holder = FromHandle(handle);
  return holder ? static_cast<jint>(holder->sink()->server_port()) : 0;
}

static void JNI_AirPlaySink_SetSurface(
    JNIEnv* env,
    jlong handle,
    const jni_zero::JavaRef<jobject>& surface) {
  auto* holder = FromHandle(handle);
  if (!holder) {
    return;
  }
  if (surface.is_null()) {
    holder->SetNativeWindow(nullptr);
    return;
  }
  ANativeWindow* window = ANativeWindow_fromSurface(env, surface.obj());
  if (!window) {
    AVE_LOG(LS_WARNING)
        << "JNI_AirPlaySink_SetSurface: ANativeWindow_fromSurface failed";
    holder->SetNativeWindow(nullptr);
    return;
  }
  holder->SetNativeWindow(window);
  ANativeWindow_release(window);
}

static void JNI_AirPlaySink_SetFreerun(JNIEnv* /*env*/,
                                       jlong handle,
                                       jboolean freerun) {
  auto* holder = FromHandle(handle);
  if (holder) {
    holder->SetFreerun(freerun != JNI_FALSE);
  }
}

static std::string JNI_AirPlaySink_GetStatsSummary(JNIEnv* /*env*/,
                                                   jlong handle) {
  auto* holder = FromHandle(handle);
  if (!holder) {
    return "uninitialized";
  }
  const AirPlayMediaStats st = holder->sink()->GetStats();
  std::ostringstream oss;
  oss << "State=" << AirPlaySinkStateToString(holder->sink()->state())
      << " port=" << st.server_port << " v=" << st.video_frames_demuxed << "/"
      << st.video_frames_decoded << "/" << st.video_frames_rendered
      << " a=" << st.audio_packets_received << "/" << st.audio_frames_decoded
      << "/" << st.audio_frames_played;
  return oss.str();
}

static void JNI_AirPlaySink_Destroy(JNIEnv* /*env*/, jlong handle) {
  delete FromHandle(handle);
}

}  // namespace jni
}  // namespace ave
