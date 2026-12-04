/*
 * miracast_sink_cli.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include <dirent.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "av_cast/examples/linux/gtk_video_window.h"
#include "av_cast/miracast/miracast_config.h"
#include "av_cast/miracast/miracast_observer.h"
#include "av_cast/miracast/miracast_pipeline.h"
#include "av_cast/miracast/miracast_sink.h"
#include "base/logging.h"
#include "media/audio/audio_device.h"
#include "media/codec/default_codec_factory.h"
#include "media/video/video_render.h"

namespace {

using ave::OK;
using ave::status_t;
using ave::StatusToString;
using ave::cast::miracast::GtkVideoWindow;
using ave::cast::miracast::kDefaultWfdRtspPort;
using ave::cast::miracast::MiracastConfig;
using ave::cast::miracast::MiracastMediaStats;
using ave::cast::miracast::MiracastObserver;
using ave::cast::miracast::MiracastPeer;
using ave::cast::miracast::MiracastPipeline;
using ave::cast::miracast::MiracastPipelineConfig;
using ave::cast::miracast::MiracastSink;
using ave::cast::miracast::MiracastSinkState;
using ave::cast::miracast::MiracastSinkStateToString;
using ave::cast::miracast::WfdAudioCodecToString;
using ave::cast::miracast::WfdDeviceTypeToString;
using ave::cast::miracast::WfdSessionParameters;

std::atomic<bool> g_interrupted{false};
GtkVideoWindow* g_active_window = nullptr;

void SignalHandler(int /*sig*/) {
  g_interrupted.store(true);
  if (g_active_window) {
    g_active_window->RequestQuit();
  }
}

bool PathExists(const std::string& path) {
  struct stat st{};
  return ::stat(path.c_str(), &st) == 0;
}

std::string FindFirstFileWithPrefix(const std::string& dir_path,
                                    const std::string& prefix) {
  DIR* dir = ::opendir(dir_path.c_str());
  if (!dir) {
    return "";
  }
  std::string result;
  while (dirent* ent = ::readdir(dir)) {
    const std::string name = ent->d_name;
    if (name.starts_with(prefix)) {
      result = dir_path + "/" + name;
      break;
    }
  }
  ::closedir(dir);
  return result;
}

// When launched via plain `sudo` (common for Wi-Fi P2P + dhcpcd), sudo strips
// XDG_RUNTIME_DIR, PULSE_SERVER, WAYLAND_DISPLAY, DISPLAY, and XAUTHORITY.
// Restore them from /run/user/<SUDO_UID> when unset so both PulseAudio/PipeWire
// sound playback and the GTK3 display window work seamlessly.
void RestoreDesktopEnvIfSudo() {
  if (::geteuid() != 0) {
    return;
  }
  const char* sudo_uid = std::getenv("SUDO_UID");
  if (!sudo_uid || sudo_uid[0] == '\0') {
    return;
  }
  const std::string runtime_dir = std::string("/run/user/") + sudo_uid;
  if (!PathExists(runtime_dir)) {
    return;
  }

  if (!std::getenv("XDG_RUNTIME_DIR")) {
    ::setenv("XDG_RUNTIME_DIR", runtime_dir.c_str(), 0);
  }
  const std::string pulse_sock = runtime_dir + "/pulse/native";
  if (!std::getenv("PULSE_SERVER") && PathExists(pulse_sock)) {
    const std::string pulse_uri = "unix:" + pulse_sock;
    ::setenv("PULSE_SERVER", pulse_uri.c_str(), 0);
  }
  const std::string bus_sock = runtime_dir + "/bus";
  if (!std::getenv("DBUS_SESSION_BUS_ADDRESS") && PathExists(bus_sock)) {
    const std::string bus_uri = "unix:path=" + bus_sock;
    ::setenv("DBUS_SESSION_BUS_ADDRESS", bus_uri.c_str(), 0);
  }
  if (!std::getenv("WAYLAND_DISPLAY") &&
      PathExists(runtime_dir + "/wayland-0")) {
    ::setenv("WAYLAND_DISPLAY", "wayland-0", 0);
  }
  if (!std::getenv("DISPLAY")) {
    if (PathExists("/tmp/.X11-unix/X0")) {
      ::setenv("DISPLAY", ":0", 0);
    } else if (PathExists("/tmp/.X11-unix/X1")) {
      ::setenv("DISPLAY", ":1", 0);
    }
  }
  if (!std::getenv("XAUTHORITY")) {
    const std::string xauth =
        FindFirstFileWithPrefix(runtime_dir, ".mutter-Xwaylandauth.");
    if (!xauth.empty()) {
      ::setenv("XAUTHORITY", xauth.c_str(), 0);
    }
  }
}

bool HasPulseSocketAvailable() {
  const char* pulse_server = std::getenv("PULSE_SERVER");
  if (pulse_server && pulse_server[0] != '\0') {
    return true;
  }
  const char* xdg = std::getenv("XDG_RUNTIME_DIR");
  if (xdg && xdg[0] != '\0') {
    return PathExists(std::string(xdg) + "/pulse/native");
  }
  return false;
}

std::shared_ptr<ave::media::AudioDevice> CreateLinuxAudioDevice(
    const std::string& backend,
    std::string* chosen_name) {
  using PlatformType = ave::media::AudioDevice::PlatformType;

  auto try_create = [](PlatformType type) {
    auto dev = ave::media::AudioDevice::CreateAudioDevice(type);
    if (dev && dev->Init() == OK) {
      return dev;
    }
    return std::shared_ptr<ave::media::AudioDevice>{};
  };

  if (backend == "pulse") {
    if (auto dev = try_create(PlatformType::kLinuxPulse)) {
      *chosen_name = "pulse";
      return dev;
    }
    return nullptr;
  }
  if (backend == "alsa") {
    if (auto dev = try_create(PlatformType::kLinuxAlsa)) {
      *chosen_name = "alsa";
      return dev;
    }
    return nullptr;
  }

  // Auto: prefer PulseAudio (routes directly to PipeWire/PulseAudio default
  // sink cleanly even under sudo once PULSE_SERVER is restored), then fall
  // back to ALSA.
  if (HasPulseSocketAvailable()) {
    if (auto dev = try_create(PlatformType::kLinuxPulse)) {
      *chosen_name = "pulse";
      return dev;
    }
  }
  if (auto dev = try_create(PlatformType::kLinuxAlsa)) {
    *chosen_name = "alsa";
    return dev;
  }
  return nullptr;
}

class HeadlessVideoRender final : public ave::media::VideoRender {
 public:
  explicit HeadlessVideoRender(const std::string& dump_yuv_path) {
    if (!dump_yuv_path.empty()) {
      yuv_file_.open(dump_yuv_path, std::ios::binary | std::ios::trunc);
      if (yuv_file_.is_open()) {
        std::cout << "[sink] dumping decoded YUV420P frames to "
                  << dump_yuv_path << std::endl;
      } else {
        std::cerr << "[sink] failed to open YUV dump file: " << dump_yuv_path
                  << std::endl;
      }
    }
  }

  ~HeadlessVideoRender() override {
    std::scoped_lock lock(mu_);
    if (yuv_file_.is_open()) {
      yuv_file_.close();
    }
  }

  void OnFrame(const std::shared_ptr<ave::media::MediaFrame>& frame) override {
    if (!frame) {
      return;
    }
    std::scoped_lock lock(mu_);
    ++frame_count_;
    const int width = frame->meta() ? frame->meta()->width() : 0;
    const int height = frame->meta() ? frame->meta()->height() : 0;
    if (frame_count_ == 1 || width != last_width_ || height != last_height_) {
      last_width_ = width;
      last_height_ = height;
      std::cout << "[render] decoded video frame #" << frame_count_ << " "
                << width << "x" << height << " (" << frame->size() << " bytes)"
                << std::endl;
    }
    if (yuv_file_.is_open() && frame->size() > 0) {
      yuv_file_.write(reinterpret_cast<const char*>(frame->data()),
                      static_cast<std::streamsize>(frame->size()));
    }
  }

  uint64_t frame_count() const {
    std::scoped_lock lock(mu_);
    return frame_count_;
  }

 private:
  mutable std::mutex mu_;
  std::ofstream yuv_file_;
  uint64_t frame_count_ = 0;
  int last_width_ = 0;
  int last_height_ = 0;
};

class CliObserver final : public MiracastObserver,
                          public MiracastPipeline::Listener {
 public:
  CliObserver(const std::string& dump_ts_path, GtkVideoWindow* window)
      : window_(window) {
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
    std::scoped_lock lock(io_mutex_);
    if (dump_file_.is_open()) {
      dump_file_.close();
    }
  }

  void OnStateChanged(MiracastSinkState state) override {
    const std::string state_str = MiracastSinkStateToString(state);
    if (window_) {
      window_->SetStatusText("AVE Miracast Sink — " + state_str);
    }
    std::scoped_lock lock(io_mutex_);
    std::cout << "[event] State -> " << state_str << std::endl;
    if (dump_file_.is_open() && state != MiracastSinkState::kStreaming) {
      dump_file_.flush();
    }
  }

  void OnPeersChanged(const std::vector<MiracastPeer>& peers) override {
    std::scoped_lock lock(io_mutex_);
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
    std::scoped_lock lock(io_mutex_);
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
    std::scoped_lock lock(io_mutex_);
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
    std::scoped_lock lock(io_mutex_);
    std::cout << "[event] Error: " << StatusToString(error) << " (" << detail
              << ")" << std::endl;
  }

  void OnPacketLoss(uint32_t lost_packets) override {
    std::scoped_lock lock(io_mutex_);
    std::cout << "[media] RTP packet loss detected: " << lost_packets
              << " packets" << std::endl;
  }

  void OnTsPacket(const uint8_t* ts_packet, size_t size) override {
    std::scoped_lock lock(io_mutex_);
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
    std::scoped_lock lock(io_mutex_);
    std::cout << "[media] Video format: " << format->mime() << " "
              << format->width() << "x" << format->height() << std::endl;
  }

  void OnAudioFormatChanged(
      const std::shared_ptr<ave::media::MediaMeta>& format) override {
    if (!format) {
      return;
    }
    std::scoped_lock lock(io_mutex_);
    std::cout << "[media] Audio format: " << format->mime() << " "
              << format->sample_rate() << "Hz" << std::endl;
  }

 private:
  GtkVideoWindow* window_ = nullptr;
  std::mutex io_mutex_;
  std::ofstream dump_file_;
  size_t dump_bytes_since_flush_ = 0;
};

void PrintUsage(const char* argv0) {
  std::cout
      << "Usage: " << argv0 << " [options]\n"
      << "Options:\n"
      << "  --ctrl-path <path>      wpa_supplicant control socket "
         "(default: /run/wpa_supplicant/wlan0)\n"
      << "  --name <name>           Miracast Sink device name "
         "(default: AVE Miracast Sink)\n"
      << "  --rtp-port <port>       Local UDP RTP port (default: 19000, "
         "0=auto)\n"
      << "  --dump-ts <file>        Dump incoming MPEG-2 TS packets to file\n"
      << "  --play / --no-play      Enable/disable decode & playback "
         "(default: on)\n"
      << "  --no-window             Disable GTK3 video display window "
         "(headless CLI)\n"
      << "  --no-audio              Disable audio output\n"
      << "  --audio-backend <mode>  Linux audio backend: auto|pulse|alsa "
         "(default: auto)\n"
      << "  --dump-yuv <file>       Dump decoded YUV420P video frames\n"
      << "  --no-freerun            Disable freerun mode (default: "
         "freerun=true)\n"
      << "  --replay-ts <file>      Offline decode & play a dumped .ts file\n"
      << "  --direct <ip:port>      Bypass Wi-Fi P2P and connect directly to "
         "RTSP Source\n"
      << "  --no-auto-accept        Do not auto-accept inbound PBC P2P "
         "requests\n"
      << "  --help                  Show this help message\n";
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
      << "  freerun <on|off>     Toggle freerun mode (default: on)\n"
      << "  stats                Show state, negotiated params, and media "
         "stats\n"
      << "  disconnect           Teardown Miracast session & disconnect P2P\n"
      << "  help                 Show commands\n"
      << "  quit / exit          Shutdown and exit\n";
}

// Reads one line from stdin while remaining responsive to g_interrupted (so
// closing the GTK window or pressing Ctrl+C exits cleanly without blocking).
bool ReadLineInterruptible(std::string* out_line, std::string* pending_buf) {
  while (!g_interrupted.load()) {
    const size_t nl = pending_buf->find('\n');
    if (nl != std::string::npos) {
      *out_line = pending_buf->substr(0, nl);
      if (!out_line->empty() && out_line->back() == '\r') {
        out_line->pop_back();
      }
      pending_buf->erase(0, nl + 1);
      return true;
    }

    pollfd pfd{};
    pfd.fd = STDIN_FILENO;
    pfd.events = POLLIN;
    const int ret = ::poll(&pfd, 1, 100);
    if (ret < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (ret == 0) {
      continue;
    }
    if ((pfd.revents & (POLLIN | POLLHUP)) != 0) {
      std::array<char, 256> buf{};
      const ssize_t n = ::read(STDIN_FILENO, buf.data(), buf.size());
      if (n <= 0) {
        if (!pending_buf->empty()) {
          *out_line = std::move(*pending_buf);
          pending_buf->clear();
          return true;
        }
        return false;
      }
      pending_buf->append(buf.data(), static_cast<size_t>(n));
    }
  }
  return false;
}

void RunInteractiveCliLoop(MiracastSink* sink, GtkVideoWindow* window) {
  PrintHelp();
  std::string pending_buf;
  std::string line;

  while (!g_interrupted.load()) {
    std::cout << "miracast> " << std::flush;
    if (!ReadLineInterruptible(&line, &pending_buf)) {
      break;
    }
    std::istringstream iss(line);
    std::string cmd;
    iss >> cmd;
    if (cmd.empty()) {
      continue;
    }
    if (cmd == "quit" || cmd == "exit") {
      g_interrupted.store(true);
      break;
    }
    if (cmd == "help") {
      PrintHelp();
    } else if (cmd == "start") {
      std::cout << "Start -> " << StatusToString(sink->Start()) << std::endl;
    } else if (cmd == "stop") {
      std::cout << "Stop -> " << StatusToString(sink->Stop()) << std::endl;
    } else if (cmd == "peers") {
      auto peers = sink->GetPeers();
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
        std::cout << "Connect -> " << StatusToString(sink->Connect(mac))
                  << std::endl;
      }
    } else if (cmd == "accept") {
      std::string mac, pin;
      iss >> mac >> pin;
      if (mac.empty()) {
        std::cout << "Usage: accept <mac> [pin]" << std::endl;
      } else {
        std::cout << "AcceptConnection -> "
                  << StatusToString(sink->AcceptConnection(mac, pin))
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
                  << StatusToString(sink->StartSessionDirect(ip, port))
                  << std::endl;
      }
    } else if (cmd == "idr") {
      std::cout << "RequestIdr -> " << StatusToString(sink->RequestIdr())
                << std::endl;
    } else if (cmd == "pause") {
      std::cout << "Pause -> " << StatusToString(sink->Pause()) << std::endl;
    } else if (cmd == "resume") {
      std::cout << "Resume -> " << StatusToString(sink->Resume()) << std::endl;
    } else if (cmd == "freerun") {
      std::string val;
      iss >> val;
      if (val == "on" || val == "true" || val == "1") {
        sink->SetFreerun(true);
        std::cout << "freerun -> true" << std::endl;
      } else if (val == "off" || val == "false" || val == "0") {
        sink->SetFreerun(false);
        std::cout << "freerun -> false" << std::endl;
      } else {
        std::cout << "Usage: freerun <on|off> (currently: "
                  << (sink->freerun() ? "on" : "off") << ")" << std::endl;
      }
    } else if (cmd == "disconnect") {
      std::cout << "Disconnect -> " << StatusToString(sink->Disconnect())
                << std::endl;
    } else if (cmd == "stats") {
      const MiracastMediaStats st = sink->GetMediaStats();
      std::cout << "State: " << MiracastSinkStateToString(sink->GetState())
                << " (freerun=" << (sink->freerun() ? "true" : "false") << ")"
                << "\n  local_rtp_port: " << st.local_rtp_port
                << "\n  rtp_packets: " << st.rtp_packets_received
                << " (lost=" << st.rtp_packets_lost << ")"
                << "\n  ts_packets: " << st.ts_packets_parsed
                << "\n  video_frames: demuxed=" << st.video_frames_demuxed
                << " decoded=" << st.video_frames_decoded
                << " rendered=" << st.video_frames_rendered << " ("
                << st.video_mime << " " << st.video_width << "x"
                << st.video_height << ")"
                << "\n  audio_frames: demuxed=" << st.audio_frames_demuxed
                << " decoded=" << st.audio_frames_decoded
                << " played=" << st.audio_frames_played << " (" << st.audio_mime
                << ")"
                << "\n  bytes_received: " << st.bytes_received << std::endl;
    } else {
      std::cout << "Unknown command: " << cmd << " (type 'help')" << std::endl;
    }
  }

  if (window) {
    window->RequestQuit();
  }
}

int ReplayTsFile(const std::string& ts_path,
                 const MiracastConfig& config,
                 GtkVideoWindow* gtk_window,
                 const std::shared_ptr<HeadlessVideoRender>& headless_render) {
  std::ifstream in(ts_path, std::ios::binary);
  if (!in.is_open()) {
    std::cerr << "Failed to open TS file for replay: " << ts_path << std::endl;
    return 1;
  }

  MiracastPipelineConfig pipe_cfg;
  pipe_cfg.rtp_port = 0;
  pipe_cfg.codec_factory = config.codec_factory;
  pipe_cfg.video_render = config.video_render;
  pipe_cfg.audio_device = config.audio_device;
  pipe_cfg.freerun = config.freerun;

  MiracastPipeline pipeline(pipe_cfg);
  MiracastMediaStats final_stats{};

  auto feed_fn = [&]() {
    std::array<uint8_t, 188 * 7> chunk{};
    while (!g_interrupted.load() && in.good()) {
      in.read(reinterpret_cast<char*>(chunk.data()),
              static_cast<std::streamsize>(chunk.size()));
      const auto got = static_cast<size_t>(in.gcount());
      const size_t aligned = (got / 188) * 188;
      if (aligned > 0) {
        pipeline.FeedRtpPacket(chunk.data(), aligned);
      }
      // Pace replay roughly near typical Miracast ~5-8 Mbps bitrate so audio
      // and video can be observed smoothly during offline testing.
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    final_stats = pipeline.GetStats();
    pipeline.Stop();
    if (gtk_window) {
      gtk_window->RequestQuit();
    }
  };

  if (gtk_window) {
    gtk_window->SetStatusText("Replaying " + ts_path + "...");
    std::thread feeder(feed_fn);
    gtk_window->RunMainLoop();
    g_interrupted.store(true);
    if (feeder.joinable()) {
      feeder.join();
    }
  } else {
    feed_fn();
  }

  std::cout << "Replay finished (" << ts_path << "):\n"
            << "  ts_packets: " << final_stats.ts_packets_parsed
            << "\n  video: demuxed=" << final_stats.video_frames_demuxed
            << " decoded=" << final_stats.video_frames_decoded
            << " rendered=" << final_stats.video_frames_rendered << " ("
            << final_stats.video_mime << " " << final_stats.video_width << "x"
            << final_stats.video_height << ")"
            << "\n  audio: demuxed=" << final_stats.audio_frames_demuxed
            << " decoded=" << final_stats.audio_frames_decoded
            << " played=" << final_stats.audio_frames_played << " ("
            << final_stats.audio_mime << ")" << std::endl;
  if (gtk_window) {
    std::cout << "  GtkVideoWindow frames: "
              << gtk_window->rendered_frame_count() << std::endl;
  } else if (headless_render) {
    std::cout << "  HeadlessVideoRender frames: "
              << headless_render->frame_count() << std::endl;
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::signal(SIGINT, SignalHandler);
  std::signal(SIGTERM, SignalHandler);

  RestoreDesktopEnvIfSudo();

  MiracastConfig config;
  std::string dump_ts_path;
  std::string dump_yuv_path;
  std::string replay_ts_path;
  std::string direct_target;
  std::string audio_backend = "auto";
  bool enable_play = true;
  bool disable_window = false;
  bool disable_audio = false;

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
    } else if (arg == "--play") {
      enable_play = true;
    } else if (arg == "--no-play") {
      enable_play = false;
    } else if (arg == "--no-window") {
      disable_window = true;
    } else if (arg == "--no-audio") {
      disable_audio = true;
    } else if (arg == "--audio-backend" && i + 1 < argc) {
      audio_backend = argv[++i];
    } else if (arg == "--dump-yuv" && i + 1 < argc) {
      dump_yuv_path = argv[++i];
      enable_play = true;
    } else if (arg == "--no-freerun") {
      config.freerun = false;
    } else if (arg == "--replay-ts" && i + 1 < argc) {
      replay_ts_path = argv[++i];
      enable_play = true;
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

  std::unique_ptr<GtkVideoWindow> gtk_window;
  std::shared_ptr<HeadlessVideoRender> headless_render;
  std::string chosen_audio = "off";

  if (enable_play) {
    config.codec_factory = std::make_shared<ave::media::DefaultCodecFactory>();

    int gtk_argc = 0;
    char** gtk_argv = nullptr;
    if (!disable_window && GtkVideoWindow::TryInitGtk(&gtk_argc, &gtk_argv)) {
      gtk_window =
          std::make_unique<GtkVideoWindow>(config.device_name, dump_yuv_path);
      if (gtk_window->Create([]() { g_interrupted.store(true); })) {
        g_active_window = gtk_window.get();
        config.video_render = gtk_window->video_render();
      } else {
        gtk_window.reset();
      }
    }

    if (!config.video_render) {
      if (!disable_window) {
        std::cout << "[sink] GTK display unavailable; running headless"
                  << std::endl;
      }
      headless_render = std::make_shared<HeadlessVideoRender>(dump_yuv_path);
      config.video_render = headless_render;
    }

    if (!disable_audio) {
      config.audio_device =
          CreateLinuxAudioDevice(audio_backend, &chosen_audio);
      if (!config.audio_device) {
        std::cerr << "[sink] AudioDevice init failed (backend=" << audio_backend
                  << "); continuing without audio" << std::endl;
      }
    }
    std::cout << "[sink] playback enabled (window="
              << (gtk_window ? "gtk3" : "headless")
              << ", audio=" << chosen_audio
              << ", freerun=" << (config.freerun ? "true" : "false") << ")"
              << std::endl;
  }

  if (!replay_ts_path.empty()) {
    const int ret =
        ReplayTsFile(replay_ts_path, config, gtk_window.get(), headless_render);
    g_active_window = nullptr;
    return ret;
  }

  CliObserver observer(dump_ts_path, gtk_window.get());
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
      g_active_window = nullptr;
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
      g_active_window = nullptr;
      return 1;
    }
    auto dev = sink.GetLocalDevice();
    std::cout << "Initialized. Local P2P MAC=" << dev.device_address
              << " name=\"" << dev.device_name << "\"" << std::endl;
  }

  if (gtk_window) {
    std::thread cli_thread(
        [&]() { RunInteractiveCliLoop(&sink, gtk_window.get()); });
    gtk_window->RunMainLoop();
    g_interrupted.store(true);
    if (cli_thread.joinable()) {
      cli_thread.join();
    }
  } else {
    RunInteractiveCliLoop(&sink, nullptr);
  }

  g_active_window = nullptr;
  sink.SetMediaSink(nullptr);
  sink.SetObserver(nullptr);
  sink.Shutdown();
  return 0;
}
