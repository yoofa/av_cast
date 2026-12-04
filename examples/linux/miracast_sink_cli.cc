/*
 * miracast_sink_cli.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include <atomic>
#include <csignal>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include "av_cast/miracast/miracast_config.h"
#include "av_cast/miracast/miracast_observer.h"
#include "av_cast/miracast/miracast_pipeline.h"
#include "av_cast/miracast/miracast_sink.h"
#include "base/logging.h"

namespace {

using ave::OK;
using ave::status_t;
using ave::StatusToString;
using ave::cast::miracast::kDefaultMiracastRtpPort;
using ave::cast::miracast::kDefaultWfdRtspPort;
using ave::cast::miracast::MiracastConfig;
using ave::cast::miracast::MiracastMediaStats;
using ave::cast::miracast::MiracastObserver;
using ave::cast::miracast::MiracastPeer;
using ave::cast::miracast::MiracastPipeline;
using ave::cast::miracast::MiracastSink;
using ave::cast::miracast::MiracastSinkState;
using ave::cast::miracast::MiracastSinkStateToString;
using ave::cast::miracast::WfdAudioCodecToString;
using ave::cast::miracast::WfdDeviceTypeToString;
using ave::cast::miracast::WfdSessionParameters;

std::atomic<bool> g_interrupted{false};

void SignalHandler(int /*sig*/) {
  g_interrupted.store(true);
}

class CliObserver final : public MiracastObserver,
                          public MiracastPipeline::Listener {
 public:
  explicit CliObserver(const std::string& dump_ts_path) {
    if (!dump_ts_path.empty()) {
      dump_file_.open(dump_ts_path, std::ios::binary | std::ios::trunc);
      if (dump_file_.is_open()) {
        std::cout << "[sink] dumping incoming MPEG-2 TS packets to "
                  << dump_ts_path << std::endl;
      } else {
        std::cerr << "[sink] failed to open TS dump file: " << dump_ts_path
                  << std::endl;
      }
    }
  }

  ~CliObserver() override {
    std::lock_guard<std::mutex> lock(io_mutex_);
    if (dump_file_.is_open()) {
      dump_file_.close();
    }
  }

  void OnStateChanged(MiracastSinkState state) override {
    std::lock_guard<std::mutex> lock(io_mutex_);
    std::cout << "[event] State -> " << MiracastSinkStateToString(state)
              << std::endl;
    if (dump_file_.is_open() && state != MiracastSinkState::kStreaming) {
      dump_file_.flush();
    }
  }

  void OnPeersChanged(const std::vector<MiracastPeer>& peers) override {
    std::lock_guard<std::mutex> lock(io_mutex_);
    std::cout << "[event] Peers (" << peers.size() << "):" << std::endl;
    for (const auto& p : peers) {
      std::cout << "  " << p.device_address << "  name=\"" << p.device_name
                << "\"";
      if (p.has_wfd) {
        std::cout << "  wfd=" << WfdDeviceTypeToString(p.wfd_info.device_type)
                  << " port=" << p.wfd_info.control_port
                  << " avail=" << (p.wfd_info.session_available ? "yes" : "no");
      }
      std::cout << std::endl;
    }
  }

  void OnConnectionRequested(
      const ave::base::WifiP2pConnectionRequest& req) override {
    std::lock_guard<std::mutex> lock(io_mutex_);
    std::cout << "[event] ConnectionRequested peer=" << req.peer_address
              << " name=\"" << req.peer_name << "\" method="
              << ave::base::net::wifi_p2p::WifiP2pWpsMethodToString(
                     req.wps_method);
    if (!req.pin.empty()) {
      std::cout << " pin=" << req.pin;
    }
    std::cout << std::endl;
  }

  void OnParametersNegotiated(const WfdSessionParameters& params) override {
    std::lock_guard<std::mutex> lock(io_mutex_);
    std::cout << "[event] WFD Parameters negotiated:";
    if (params.video && params.video->mode.IsValid()) {
      std::cout << " video=" << params.video->mode.width << "x"
                << params.video->mode.height << "@" << params.video->mode.fps
                << (params.video->mode.interlaced ? "i" : "p");
    }
    if (params.audio) {
      std::cout << " audio=" << WfdAudioCodecToString(params.audio->codec)
                << " " << params.audio->sample_rate << "Hz/"
                << params.audio->channels << "ch";
    }
    if (!params.presentation_url_0.empty()) {
      std::cout << " url=" << params.presentation_url_0;
    }
    std::cout << std::endl;
  }

  void OnError(status_t error, const std::string& detail) override {
    std::lock_guard<std::mutex> lock(io_mutex_);
    std::cout << "[event] Error: " << StatusToString(error) << " (" << detail
              << ")" << std::endl;
  }

  void OnPacketLoss(uint32_t lost_packets) override {
    std::lock_guard<std::mutex> lock(io_mutex_);
    std::cout << "[media] RTP packet loss detected: " << lost_packets
              << " packets" << std::endl;
  }

  void OnTsPacket(const uint8_t* ts_packet, size_t size) override {
    std::lock_guard<std::mutex> lock(io_mutex_);
    if (dump_file_.is_open()) {
      dump_file_.write(reinterpret_cast<const char*>(ts_packet),
                       static_cast<std::streamsize>(size));
      dump_bytes_since_flush_ += size;
      if (dump_bytes_since_flush_ >= 64 * 1024) {
        dump_file_.flush();
        dump_bytes_since_flush_ = 0;
      }
    }
  }

  void OnVideoFormatChanged(
      const std::shared_ptr<ave::media::MediaMeta>& format) override {
    if (!format) {
      return;
    }
    std::lock_guard<std::mutex> lock(io_mutex_);
    std::cout << "[media] Video format: " << format->mime() << " "
              << format->width() << "x" << format->height() << std::endl;
  }

  void OnAudioFormatChanged(
      const std::shared_ptr<ave::media::MediaMeta>& format) override {
    if (!format) {
      return;
    }
    std::lock_guard<std::mutex> lock(io_mutex_);
    std::cout << "[media] Audio format: " << format->mime() << " "
              << format->sample_rate() << "Hz" << std::endl;
  }

 private:
  std::mutex io_mutex_;
  std::ofstream dump_file_;
  size_t dump_bytes_since_flush_ = 0;
};

void PrintUsage(const char* argv0) {
  std::cout
      << "Usage: " << argv0 << " [options]\n"
      << "Options:\n"
      << "  --ctrl-path <path>   wpa_supplicant control socket "
         "(default: /run/wpa_supplicant/wlan0)\n"
      << "  --name <name>        Miracast Sink device name "
         "(default: AVE Miracast Sink)\n"
      << "  --rtp-port <port>    Local UDP RTP port (default: 19000, 0=auto)\n"
      << "  --dump-ts <file>     Dump incoming MPEG-2 TS packets to file\n"
      << "  --direct <ip:port>   Bypass Wi-Fi P2P and connect directly to "
         "RTSP Source\n"
      << "  --no-auto-accept     Do not auto-accept inbound PBC P2P requests\n"
      << "  --help               Show this help message\n";
}

void PrintHelp() {
  std::cout
      << "Commands:\n"
      << "  start                Start listening & discovering as Miracast "
         "Sink\n"
      << "  stop                 Stop listening/discovering and active cast\n"
      << "  peers                List discovered peers and WFD info\n"
      << "  connect <mac>        Connect to a WFD Source via Wi-Fi Direct\n"
      << "  accept <mac> [pin]   Accept inbound Wi-Fi Direct connection\n"
      << "  direct <ip> [port]   Connect RTSP directly to Source (bypass P2P)\n"
      << "  idr                  Send M13 wfd_idr_request\n"
      << "  pause                Send M9 PAUSE\n"
      << "  resume               Send M7 PLAY\n"
      << "  stats                Show state, negotiated params, and media "
         "stats\n"
      << "  disconnect           Teardown Miracast session & disconnect P2P\n"
      << "  help                 Show commands\n"
      << "  quit / exit          Shutdown and exit\n";
}

}  // namespace

int main(int argc, char** argv) {
  std::signal(SIGINT, SignalHandler);
  std::signal(SIGTERM, SignalHandler);

  MiracastConfig config;
  std::string dump_ts_path;
  std::string direct_target;

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--ctrl-path" && i + 1 < argc) {
      config.p2p_config.ctrl_path = argv[++i];
    } else if (arg == "--name" && i + 1 < argc) {
      config.device_name = argv[++i];
    } else if (arg == "--rtp-port" && i + 1 < argc) {
      config.rtp_port = static_cast<uint16_t>(std::stoi(argv[++i]));
    } else if (arg == "--dump-ts" && i + 1 < argc) {
      dump_ts_path = argv[++i];
    } else if (arg == "--direct" && i + 1 < argc) {
      direct_target = argv[++i];
    } else if (arg == "--no-auto-accept") {
      config.auto_accept_connections = false;
    } else if (arg == "--help" || arg == "-h") {
      PrintUsage(argv[0]);
      return 0;
    } else {
      std::cerr << "Unknown option: " << arg << std::endl;
      PrintUsage(argv[0]);
      return 1;
    }
  }

  CliObserver observer(dump_ts_path);
  MiracastSink sink(config);
  sink.SetObserver(&observer);
  sink.SetMediaSink(&observer);

  if (!direct_target.empty()) {
    std::string ip = direct_target;
    uint16_t port = kDefaultWfdRtspPort;
    const size_t colon = direct_target.rfind(':');
    if (colon != std::string::npos) {
      ip = direct_target.substr(0, colon);
      port = static_cast<uint16_t>(std::stoi(direct_target.substr(colon + 1)));
    }
    std::cout << "Starting direct Miracast session to " << ip << ":" << port
              << std::endl;
    status_t err = sink.StartSessionDirect(ip, port);
    if (err != OK) {
      std::cerr << "StartSessionDirect failed: " << StatusToString(err)
                << std::endl;
      return 1;
    }
  } else {
    std::cout << "Initializing MiracastSink (ctrl_path="
              << config.p2p_config.ctrl_path << ", name=\""
              << config.device_name << "\", rtp_port=" << config.rtp_port
              << ")..." << std::endl;
    status_t err = sink.Initialize();
    if (err != OK) {
      std::cerr << "Initialize failed: " << StatusToString(err) << std::endl;
      return 1;
    }
    auto dev = sink.GetLocalDevice();
    std::cout << "Initialized. Local P2P MAC=" << dev.device_address
              << " name=\"" << dev.device_name << "\"" << std::endl;
  }

  PrintHelp();

  std::string line;
  while (!g_interrupted.load() && std::cout << "miracast> " &&
         std::getline(std::cin, line)) {
    std::istringstream iss(line);
    std::string cmd;
    iss >> cmd;
    if (cmd.empty()) {
      continue;
    }
    if (cmd == "quit" || cmd == "exit") {
      break;
    } else if (cmd == "help") {
      PrintHelp();
    } else if (cmd == "start") {
      std::cout << "Start -> " << StatusToString(sink.Start()) << std::endl;
    } else if (cmd == "stop") {
      std::cout << "Stop -> " << StatusToString(sink.Stop()) << std::endl;
    } else if (cmd == "peers") {
      auto peers = sink.GetPeers();
      std::cout << "Peers (" << peers.size() << "):" << std::endl;
      for (const auto& p : peers) {
        std::cout << "  " << p.device_address << " name=\"" << p.device_name
                  << "\"";
        if (p.has_wfd) {
          std::cout << " " << p.wfd_info.ToString();
        }
        std::cout << std::endl;
      }
    } else if (cmd == "connect") {
      std::string mac;
      iss >> mac;
      if (mac.empty()) {
        std::cout << "Usage: connect <mac>" << std::endl;
      } else {
        std::cout << "Connect -> " << StatusToString(sink.Connect(mac))
                  << std::endl;
      }
    } else if (cmd == "accept") {
      std::string mac, pin;
      iss >> mac >> pin;
      if (mac.empty()) {
        std::cout << "Usage: accept <mac> [pin]" << std::endl;
      } else {
        std::cout << "AcceptConnection -> "
                  << StatusToString(sink.AcceptConnection(mac, pin))
                  << std::endl;
      }
    } else if (cmd == "direct") {
      std::string ip;
      uint16_t port = kDefaultWfdRtspPort;
      iss >> ip >> port;
      if (ip.empty()) {
        std::cout << "Usage: direct <ip> [port]" << std::endl;
      } else {
        std::cout << "StartSessionDirect -> "
                  << StatusToString(sink.StartSessionDirect(ip, port))
                  << std::endl;
      }
    } else if (cmd == "idr") {
      std::cout << "RequestIdr -> " << StatusToString(sink.RequestIdr())
                << std::endl;
    } else if (cmd == "pause") {
      std::cout << "Pause -> " << StatusToString(sink.Pause()) << std::endl;
    } else if (cmd == "resume") {
      std::cout << "Resume -> " << StatusToString(sink.Resume()) << std::endl;
    } else if (cmd == "disconnect") {
      std::cout << "Disconnect -> " << StatusToString(sink.Disconnect())
                << std::endl;
    } else if (cmd == "stats") {
      const MiracastMediaStats st = sink.GetMediaStats();
      std::cout << "State: " << MiracastSinkStateToString(sink.GetState())
                << "\n  local_rtp_port: " << st.local_rtp_port
                << "\n  rtp_packets: " << st.rtp_packets_received
                << " (lost=" << st.rtp_packets_lost << ")"
                << "\n  ts_packets: " << st.ts_packets_parsed
                << "\n  video_frames: " << st.video_frames_demuxed << " ("
                << st.video_mime << " " << st.video_width << "x"
                << st.video_height << ")"
                << "\n  audio_frames: " << st.audio_frames_demuxed << " ("
                << st.audio_mime << ")"
                << "\n  bytes_received: " << st.bytes_received << std::endl;
    } else {
      std::cout << "Unknown command: " << cmd << " (type 'help')" << std::endl;
    }
  }

  sink.SetMediaSink(nullptr);
  sink.SetObserver(nullptr);
  sink.Shutdown();
  return 0;
}
