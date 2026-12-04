/*
 * miracast_sink_jni.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/android/jni/miracast_sink_jni.h"

#include <jni.h>

#include <cstdint>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "av_cast/miracast/miracast_config.h"
#include "av_cast/miracast/miracast_observer.h"
#include "av_cast/miracast/miracast_sink.h"
#include "base/android/jni/jni_string.h"
#include "base/android/jni/jvm.h"
#include "base/errors.h"
#include "jni_headers/av_cast/android/generated_miracast_jni/MiracastSink_jni.h"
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
    sink_ = std::make_unique<MiracastSink>(cfg);
    sink_->SetObserver(this);
  }

  ~MiracastSinkJniHolder() override {
    if (sink_) {
      sink_->SetObserver(nullptr);
      sink_->Shutdown();
      sink_.reset();
    }
  }

  MiracastSink* sink() { return sink_.get(); }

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
};

MiracastSinkJniHolder* FromHandle(jlong handle) {
  return reinterpret_cast<MiracastSinkJniHolder*>(handle);
}

}  // namespace

static jlong JNI_MiracastSink_Create(JNIEnv* env,
                                     const jni_zero::JavaRef<jobject>& j_caller,
                                     std::string& device_name,
                                     jint rtp_port) {
  auto* holder =
      new MiracastSinkJniHolder(env, j_caller, device_name, rtp_port);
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
                                     std::string& peer_address) {
  auto* holder = FromHandle(handle);
  return holder ? static_cast<jint>(holder->sink()->Connect(peer_address))
                : static_cast<jint>(NO_INIT);
}

static jint JNI_MiracastSink_StartSessionDirect(JNIEnv* /*env*/,
                                                jlong handle,
                                                std::string& peer_ip,
                                                jint rtsp_port) {
  auto* holder = FromHandle(handle);
  if (!holder || rtsp_port <= 0 || rtsp_port > 65535) {
    return static_cast<jint>(BAD_VALUE);
  }
  return static_cast<jint>(holder->sink()->StartSessionDirect(
      peer_ip, static_cast<uint16_t>(rtsp_port)));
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
      << " vFrames=" << st.video_frames_demuxed
      << " aFrames=" << st.audio_frames_demuxed;
  return oss.str();
}

static void JNI_MiracastSink_Destroy(JNIEnv* /*env*/, jlong handle) {
  delete FromHandle(handle);
}

}  // namespace jni
}  // namespace ave
