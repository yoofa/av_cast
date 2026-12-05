/*
 * miracast_config.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_MIRACAST_MIRACAST_CONFIG_H_
#define AV_CAST_MIRACAST_MIRACAST_CONFIG_H_

#include <cstdint>
#include <memory>
#include <string>

#include "av_cast/miracast/miracast_pipeline.h"
#include "av_cast/miracast/miracast_session.h"
#include "av_cast/miracast/wfd/wfd_capabilities.h"
#include "av_cast/miracast/wfd/wfd_device_info.h"
#include "base/net/wifi_p2p/wifi_p2p_types.h"

namespace ave {
namespace base {
class TaskRunnerFactory;
namespace net {
class SocketThread;
}  // namespace net
}  // namespace base

namespace cast {
namespace miracast {

enum class MiracastSinkState {
  kUninitialized = 0,
  kIdle,
  kDiscovering,
  kP2pConnecting,
  kRtspNegotiating,
  kStreaming,
  kPaused,
  kDisconnecting,
  kError,
};

inline const char* MiracastSinkStateToString(MiracastSinkState state) {
  switch (state) {
    case MiracastSinkState::kUninitialized:
      return "UNINITIALIZED";
    case MiracastSinkState::kIdle:
      return "IDLE";
    case MiracastSinkState::kDiscovering:
      return "DISCOVERING";
    case MiracastSinkState::kP2pConnecting:
      return "P2P_CONNECTING";
    case MiracastSinkState::kRtspNegotiating:
      return "RTSP_NEGOTIATING";
    case MiracastSinkState::kStreaming:
      return "STREAMING";
    case MiracastSinkState::kPaused:
      return "PAUSED";
    case MiracastSinkState::kDisconnecting:
      return "DISCONNECTING";
    case MiracastSinkState::kError:
      return "ERROR";
  }
  return "UNKNOWN";
}

struct MiracastPeer {
  std::string device_address;
  std::string device_name;
  bool has_wfd = false;
  bool is_wfd_source = false;
  WfdDeviceInfo wfd_info;
};

struct MiracastConfig {
  // Friendly Wi-Fi Direct / Miracast Sink name advertised to Sources.
  std::string device_name = "AVE Miracast Sink";

  // Underlying Wi-Fi Direct configuration (Linux wpa_supplicant ctrl_path, GO
  // subnet, timeouts, etc.).
  base::WifiP2pConfig p2p_config;

  // Local WFD Device Info advertised in Wi-Fi P2P WFD IEs.
  WfdDeviceInfo wfd_device_info = WfdDeviceInfo::CreatePrimarySink();

  // Local Sink capabilities reported during WFD M3 GET_PARAMETER.
  WfdCapabilities capabilities = WfdCapabilities::CreateDefaultSink();

  // Preferred local UDP RTP port (0 lets the OS assign an ephemeral port).
  uint16_t rtp_port = kDefaultMiracastRtpPort;

  // Whether Start() should also run active P2P discovery (P2P_FIND) in
  // addition to P2P listen (P2P_LISTEN). Defaults to false so a Miracast Sink
  // stays parked on its listen channel for fast, reliable inbound Source
  // connections without channel-hopping away during GO negotiation.
  bool enable_active_discovery = false;

  // Automatically accept inbound PBC connection requests from WFD Sources.
  bool auto_accept_connections = true;

  // Automatically request an H.264 IDR keyframe via M13 when RTP packet loss
  // is detected by MiracastPipeline.
  bool auto_request_idr_on_packet_loss = true;

  // Optional shared network Reactor thread used strictly for non-blocking
  // socket I/O (Wi-Fi P2P ctrl socket, RTSP TCP, RTP UDP). Matches
  // base::net::MdnsManagerConfig::io_thread so multiple network services can
  // share a single application-wide SocketThread. When null, MiracastSink
  // creates and owns one internal SocketThread.
  base::net::SocketThread* io_thread = nullptr;

  // Optional TaskRunnerFactory used to create business/media TaskRunners
  // (control state machine, MPEG-2 TS demux, decode, playback). When null,
  // the default TaskRunnerFactory is used.
  base::TaskRunnerFactory* task_runner_factory = nullptr;

  // Session RTSP tuning (connect retries, keep-alive timeout, etc.).
  MiracastSessionConfig session_config;

  // Pipeline tuning (UDP receive buffer size, etc.).
  MiracastPipelineConfig pipeline_config;

  // Optional injected media decoding & playback components (all from media/).
  // Passed into MiracastPipeline when a Miracast session starts.
  std::shared_ptr<media::CodecFactory> codec_factory;
  std::shared_ptr<media::VideoRender> video_render;
  std::shared_ptr<media::AudioDevice> audio_device;

  // Controls A/V sync mode (true = freerun immediate render/playback until
  // shared media::AvSyncController is integrated).
  bool freerun = true;
};

}  // namespace miracast
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_MIRACAST_MIRACAST_CONFIG_H_
