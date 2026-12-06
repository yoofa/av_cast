/*
 * airplay_config.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_AIRPLAY_AIRPLAY_CONFIG_H_
#define AV_CAST_AIRPLAY_AIRPLAY_CONFIG_H_

#include <array>
#include <cstdint>
#include <memory>
#include <string>

namespace ave {
namespace base {
class TaskRunnerFactory;
namespace net {
class SocketThread;
namespace mdns {
class MdnsManager;
}  // namespace mdns
}  // namespace net
}  // namespace base

namespace media {
class AudioDevice;
class CodecFactory;
class VideoRender;
}  // namespace media

namespace cast {
namespace airplay {

constexpr uint16_t kDefaultAirPlayPort = 7000;
constexpr uint16_t kDefaultRaopPort = 7000;

enum class AirPlaySinkState {
  kUninitialized = 0,
  kIdle,
  kAdvertising,
  kPairing,
  kNegotiating,
  kStreaming,
  kPaused,
  kDisconnecting,
  kError,
};

inline const char* AirPlaySinkStateToString(AirPlaySinkState state) {
  switch (state) {
    case AirPlaySinkState::kUninitialized:
      return "UNINITIALIZED";
    case AirPlaySinkState::kIdle:
      return "IDLE";
    case AirPlaySinkState::kAdvertising:
      return "ADVERTISING";
    case AirPlaySinkState::kPairing:
      return "PAIRING";
    case AirPlaySinkState::kNegotiating:
      return "NEGOTIATING";
    case AirPlaySinkState::kStreaming:
      return "STREAMING";
    case AirPlaySinkState::kPaused:
      return "PAUSED";
    case AirPlaySinkState::kDisconnecting:
      return "DISCONNECTING";
    case AirPlaySinkState::kError:
      return "ERROR";
  }
  return "UNKNOWN";
}

struct AirPlayClientInfo {
  std::string device_id;
  std::string name;
  std::string model;
  std::string user_agent;
  std::string remote_ip;
};

struct AirPlayMediaStats {
  uint16_t server_port = 0;
  uint16_t mirror_port = 0;
  uint16_t audio_data_port = 0;
  uint16_t audio_control_port = 0;
  uint16_t timing_port = 0;

  uint64_t video_packets_received = 0;
  uint64_t video_frames_demuxed = 0;
  uint64_t video_frames_decoded = 0;
  uint64_t video_frames_rendered = 0;
  uint64_t video_bytes_received = 0;

  uint64_t audio_packets_received = 0;
  uint64_t audio_packets_lost = 0;
  uint64_t audio_frames_decoded = 0;
  uint64_t audio_frames_played = 0;
  uint64_t audio_bytes_received = 0;

  int video_width = 0;
  int video_height = 0;
  std::string video_mime;
  std::string audio_mime;
};

struct AirPlayConfig {
  // Friendly AirPlay receiver name advertised via DNS-SD (_airplay._tcp and
  // _raop._tcp).
  std::string device_name = "AVE AirPlay";

  // 6-byte hardware MAC address used for deviceid / RAOP prefix. If all zero,
  // AirPlaySink generates a locally-administered unicast address.
  std::array<uint8_t, 6> hw_address = {0, 0, 0, 0, 0, 0};

  // Advertised Apple TV model and source version (UxPlay-compatible defaults).
  std::string model = "AppleTV3,2";
  std::string source_version = "220.68";

  // Primary RTSP/HTTP AirPlay & RAOP TCP listening port (0 = ephemeral).
  uint16_t server_port = kDefaultAirPlayPort;

  // Optional fixed media/timing ports (0 = OS-assigned ephemeral ports).
  uint16_t mirror_port = 0;
  uint16_t audio_data_port = 0;
  uint16_t audio_control_port = 0;
  uint16_t timing_port = 0;

  // Display capabilities advertised in GET /info.
  int display_width = 1920;
  int display_height = 1080;
  int refresh_rate = 60;
  int max_fps = 60;
  bool overscanned = false;
  bool support_hevc = false;

  // Advertise _airplay._tcp and _raop._tcp via base::net::mdns::MdnsManager.
  // Can be disabled in unit tests or headless loopback setups.
  bool enable_mdns = true;

  // Optional externally-owned, already-initialized MdnsManager shared across
  // services in the process. When non-null (and enable_mdns == true),
  // AirPlaySink registers _airplay._tcp and _raop._tcp on it without taking
  // ownership or calling Initialize()/Deinitialize(). When null and
  // enable_mdns == true, AirPlaySink creates and owns an internal MdnsManager.
  base::net::mdns::MdnsManager* mdns_manager = nullptr;

  // Optional shared network Reactor thread used strictly for non-blocking
  // socket I/O (mDNS, RTSP/HTTP server, TCP mirror video, UDP audio/control/
  // timing). When null, AirPlaySink owns one internal SocketThread.
  base::net::SocketThread* io_thread = nullptr;

  // Optional TaskRunnerFactory used to create business/media TaskRunners.
  // When null, the default TaskRunnerFactory is used.
  base::TaskRunnerFactory* task_runner_factory = nullptr;

  // Optional injected media decoding & playback components (from media/).
  std::shared_ptr<media::CodecFactory> codec_factory;
  std::shared_ptr<media::VideoRender> video_render;
  std::shared_ptr<media::AudioDevice> audio_device;

  // True = render video and play audio immediately without A/V sync pacing.
  bool freerun = true;
};

}  // namespace airplay
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_AIRPLAY_AIRPLAY_CONFIG_H_
