/*
 * miracast_sink_jni.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/android/jni/miracast_sink_jni.h"

#include <android/native_window_jni.h>
#include <jni.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "av_cast/android/jni/cast_io_thread.h"
#include "av_cast/miracast/miracast_config.h"
#include "av_cast/miracast/miracast_observer.h"
#include "av_cast/miracast/miracast_sink.h"
#include "base/android/jni/jni_string.h"
#include "base/android/jni/jvm.h"
#include "base/errors.h"
#include "base/logging.h"
#include "jni_headers/av_cast/android/generated_miracast_jni/MiracastSink_jni.h"
#include "media/audio/audio_device.h"
#include "media/codec/android/android_native_window_render.h"
#include "media/codec/default_codec_factory.h"
#include "third_party/jni_zero/jni_zero.h"

namespace ave {
namespace jni {

namespace {

using ave::cast::miracast::kDefaultMiracastRtpPort;
using ave::cast::miracast::MiracastConfig;
using ave::cast::miracast::MiracastMediaStats;
using ave::cast::miracast::MiracastObserver;
using ave::cast::miracast::MiracastPeer;
using ave::cast::miracast::MiracastSink;
using ave::cast::miracast::MiracastSinkState;
using ave::cast::miracast::MiracastSinkStateToString;
using ave::cast::miracast::WfdAudioCodecToString;
using ave::cast::miracast::WfdSessionParameters;

class MiracastSinkJniHolder final : public MiracastObserver {
 public:
  MiracastSinkJniHolder(JNIEnv* env,
                        const jni_zero::JavaRef<jobject>& j_sink,
                        const std::string& device_name,
                        int rtp_port)
      : j_sink_(env, j_sink) {
    MiracastConfig cfg;
    if (!device_name.empty()) {
      cfg.device_name = device_name;
    }
    cfg.rtp_port = (rtp_port >= 0 && rtp_port <= 65535)
                       ? static_cast<uint16_t>(rtp_port)
                       : kDefaultMiracastRtpPort;
    cfg.io_thread = GetSharedCastIoThread();
    cfg.codec_factory = std::make_shared<media::DefaultCodecFactory>();
    cfg.freerun = true;
    auto audio_device = media::AudioDevice::CreateAudioDevice();
    if (audio_device && audio_device->Init() == OK) {
      cfg.audio_device = std::move(audio_device);
    } else {
      AVE_LOG(LS_WARNING)
          << "MiracastSinkJniHolder: AudioDevice init failed; audio disabled";
    }
    sink_ = std::make_unique<MiracastSink>(std::move(cfg));
    sink_->SetObserver(this);
  }

  ~MiracastSinkJniHolder() override {
    if (sink_) {
      sink_->SetObserver(nullptr);
      sink_->Shutdown();
      sink_.reset();
    }
    std::scoped_lock lock(render_mutex_);
    current_render_.reset();
  }

  MiracastSink* sink() { return sink_.get(); }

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
    }
    if (sink_) {
      sink_->SetVideoRender(std::move(next_render));
    }
  }

  void OnStateChanged(MiracastSinkState state) override {
    JNIEnv* env = AttachCurrentThreadIfNeeded();
    if (!env) {
      return;
    }
    Java_MiracastSink_onNativeStateChanged(
        env, j_sink_, std::string(MiracastSinkStateToString(state)));
  }

  void OnPeersChanged(const std::vector<MiracastPeer>& peers) override {
    JNIEnv* env = AttachCurrentThreadIfNeeded();
    if (!env) {
      return;
    }
    std::vector<std::string> addresses;
    std::vector<std::string> names;
    std::vector<bool> has_wfd;
    std::vector<bool> is_wfd_source;
    std::vector<int32_t> rtsp_ports;

    addresses.reserve(peers.size());
    names.reserve(peers.size());
    has_wfd.reserve(peers.size());
    is_wfd_source.reserve(peers.size());
    rtsp_ports.reserve(peers.size());

    for (const auto& p : peers) {
      addresses.push_back(p.device_address);
      names.push_back(p.device_name);
      has_wfd.push_back(p.has_wfd);
      is_wfd_source.push_back(p.is_wfd_source);
      rtsp_ports.push_back(static_cast<int32_t>(p.wfd_info.control_port));
    }

    Java_MiracastSink_onNativePeersChanged(env, j_sink_, addresses, names,
                                           has_wfd, is_wfd_source, rtsp_ports);
  }

  void OnParametersNegotiated(const WfdSessionParameters& params) override {
    JNIEnv* env = AttachCurrentThreadIfNeeded();
    if (!env) {
      return;
    }
    std::ostringstream oss;
    if (params.video && params.video->mode.IsValid()) {
      oss << params.video->mode.width << "x" << params.video->mode.height << "@"
          << params.video->mode.fps
          << (params.video->mode.interlaced ? "i" : "p");
    }
    if (params.audio) {
      if (oss.tellp() > 0) {
        oss << " | ";
      }
      oss << WfdAudioCodecToString(params.audio->codec) << " "
          << params.audio->sample_rate << "Hz/" << params.audio->channels
          << "ch";
    }
    if (!params.presentation_url_0.empty()) {
      if (oss.tellp() > 0) {
        oss << " | ";
      }
      oss << params.presentation_url_0;
    }
    Java_MiracastSink_onNativeParametersNegotiated(env, j_sink_, oss.str());
  }

  void OnError(status_t error, const std::string& detail) override {
    JNIEnv* env = AttachCurrentThreadIfNeeded();
    if (!env) {
      return;
    }
    Java_MiracastSink_onNativeError(env, j_sink_, static_cast<jint>(error),
                                    detail);
  }

 private:
  jni_zero::ScopedJavaGlobalRef<jobject> j_sink_;
  std::unique_ptr<MiracastSink> sink_;
  std::mutex render_mutex_;
  std::shared_ptr<media::AndroidNativeWindowRender> current_render_;
};

MiracastSinkJniHolder* FromHandle(jlong handle) {
  return reinterpret_cast<MiracastSinkJniHolder*>(handle);
}

}  // namespace

static jlong JNI_MiracastSink_Create(JNIEnv* env,
                                     const jni_zero::JavaRef<jobject>& caller,
                                     std::string& deviceName,
                                     jint rtpPort) {
  auto* holder = new MiracastSinkJniHolder(env, caller, deviceName, rtpPort);
  return reinterpret_cast<jlong>(holder);
}

static jint JNI_MiracastSink_Initialize(JNIEnv* /*env*/, jlong handle) {
  auto* holder = FromHandle(handle);
  return holder ? static_cast<jint>(holder->sink()->Initialize())
                : static_cast<jint>(NO_INIT);
}

static jint JNI_MiracastSink_Start(JNIEnv* /*env*/, jlong handle) {
  auto* holder = FromHandle(handle);
  return holder ? static_cast<jint>(holder->sink()->Start())
                : static_cast<jint>(NO_INIT);
}

static jint JNI_MiracastSink_Stop(JNIEnv* /*env*/, jlong handle) {
  auto* holder = FromHandle(handle);
  return holder ? static_cast<jint>(holder->sink()->Stop())
                : static_cast<jint>(NO_INIT);
}

static jint JNI_MiracastSink_Connect(JNIEnv* /*env*/,
                                     jlong handle,
                                     std::string& peerAddress) {
  auto* holder = FromHandle(handle);
  return holder ? static_cast<jint>(holder->sink()->Connect(peerAddress))
                : static_cast<jint>(NO_INIT);
}

static jint JNI_MiracastSink_StartSessionDirect(JNIEnv* /*env*/,
                                                jlong handle,
                                                std::string& peerIp,
                                                jint rtspPort) {
  auto* holder = FromHandle(handle);
  if (!holder || rtspPort <= 0 || rtspPort > 65535) {
    return static_cast<jint>(BAD_VALUE);
  }
  return static_cast<jint>(holder->sink()->StartSessionDirect(
      peerIp, static_cast<uint16_t>(rtspPort)));
}

static jint JNI_MiracastSink_RequestIdr(JNIEnv* /*env*/, jlong handle) {
  auto* holder = FromHandle(handle);
  return holder ? static_cast<jint>(holder->sink()->RequestIdr())
                : static_cast<jint>(NO_INIT);
}

static jint JNI_MiracastSink_Disconnect(JNIEnv* /*env*/, jlong handle) {
  auto* holder = FromHandle(handle);
  return holder ? static_cast<jint>(holder->sink()->Disconnect())
                : static_cast<jint>(NO_INIT);
}

static void JNI_MiracastSink_SetSurface(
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
        << "JNI_MiracastSink_SetSurface: ANativeWindow_fromSurface failed";
    holder->SetNativeWindow(nullptr);
    return;
  }
  holder->SetNativeWindow(window);
  ANativeWindow_release(window);
}

static void JNI_MiracastSink_SetFreerun(JNIEnv* /*env*/,
                                        jlong handle,
                                        jboolean freerun) {
  auto* holder = FromHandle(handle);
  if (holder) {
    holder->sink()->SetFreerun(freerun != JNI_FALSE);
  }
}

static std::string JNI_MiracastSink_GetStatsSummary(JNIEnv* /*env*/,
                                                    jlong handle) {
  auto* holder = FromHandle(handle);
  if (!holder) {
    return "uninitialized";
  }
  const MiracastMediaStats st = holder->sink()->GetMediaStats();
  std::ostringstream oss;
  oss << "State=" << MiracastSinkStateToString(holder->sink()->GetState())
      << " port=" << st.local_rtp_port << " rtp=" << st.rtp_packets_received
      << " lost=" << st.rtp_packets_lost << " ts=" << st.ts_packets_parsed
      << " v=" << st.video_frames_demuxed << "/" << st.video_frames_decoded
      << "/" << st.video_frames_rendered << " a=" << st.audio_frames_demuxed
      << "/" << st.audio_frames_decoded << "/" << st.audio_frames_played;
  return oss.str();
}

static void JNI_MiracastSink_Destroy(JNIEnv* /*env*/, jlong handle) {
  delete FromHandle(handle);
}

}  // namespace jni
}  // namespace ave
