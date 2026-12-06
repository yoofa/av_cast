/*
 * airplay_sink_cli.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "av_cast/airplay/airplay_config.h"
#include "av_cast/airplay/airplay_observer.h"
#include "av_cast/airplay/airplay_pipeline.h"
#include "av_cast/airplay/airplay_sink.h"
#include "av_cast/examples/linux/gtk_video_window.h"
#include "base/logging.h"
#include "base/net/mdns/mdns_manager.h"
#include "base/net/socket_thread.h"
#include "media/audio/audio_device.h"
#include "media/codec/default_codec_factory.h"
#include "media/video/video_render.h"

namespace {

using ave::OK;
using ave::status_t;
using ave::StatusToString;
using ave::cast::airplay::AirPlayClientInfo;
using ave::cast::airplay::AirPlayConfig;
using ave::cast::airplay::AirPlayMediaStats;
using ave::cast::airplay::AirPlayObserver;
using ave::cast::airplay::AirPlayPipeline;
using ave::cast::airplay::AirPlaySink;
using ave::cast::airplay::AirPlaySinkState;
using ave::cast::airplay::AirPlaySinkStateToString;
using ave::cast::airplay::kDefaultAirPlayPort;
using ave::cast::miracast::GtkVideoWindow;

std::atomic<bool> g_interrupted{false};
GtkVideoWindow* g_active_window = nullptr;

void SignalHandler(int /*sig*/) {
  g_interrupted.store(true);
  if (g_active_window != nullptr) {
    g_active_window->RequestQuit();
  }
}

bool PathExists(const std::string& path) {
  struct stat st{};
  return ::stat(path.c_str(), &st) == 0;
}

bool HasPulseSocketAvailable() {
  const char* pulse_server = std::getenv("PULSE_SERVER");
  if (pulse_server != nullptr && pulse_server[0] != '\0') {
    return true;
  }
  const char* xdg = std::getenv("XDG_RUNTIME_DIR");
  if (xdg != nullptr && xdg[0] != '\0') {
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
  void OnFrame(
      const std::shared_ptr<ave::media::MediaFrame>& /*frame*/) override {
    ++frames_;
  }
  uint64_t frames() const { return frames_.load(); }

 private:
  std::atomic<uint64_t> frames_{0};
};

class BitstreamDumpListener final : public AirPlayPipeline::Listener {
 public:
  explicit BitstreamDumpListener(const std::string& path) {
    if (!path.empty()) {
      out_.open(path, std::ios::binary | std::ios::trunc);
    }
  }

  void OnVideoFrame(
      const std::shared_ptr<ave::media::MediaFrame>& frame) override {
    if (!out_.is_open() || !frame || frame->size() == 0) {
      return;
    }
    std::scoped_lock lock(mu_);
    out_.write(reinterpret_cast<const char*>(frame->data()),
               static_cast<std::streamsize>(frame->size()));
  }

 private:
  std::mutex mu_;
  std::ofstream out_;
};

class CliObserver final : public AirPlayObserver {
 public:
  void OnStateChanged(AirPlaySinkState state) override {
    std::cout << "[AirPlay] State -> " << AirPlaySinkStateToString(state)
              << "\n";
  }

  void OnClientConnected(const AirPlayClientInfo& client) override {
    std::cout << "[AirPlay] Client connected: name=\"" << client.name
              << "\" model=\"" << client.model << "\" ip=" << client.remote_ip
              << "\n";
  }

  void OnClientDisconnected(const AirPlayClientInfo& client) override {
    std::cout << "[AirPlay] Client disconnected: name=\"" << client.name
              << "\" ip=" << client.remote_ip << "\n";
  }

  void OnVideoFormatChanged(int width,
                            int height,
                            const std::string& mime) override {
    std::cout << "[AirPlay] Video format: " << width << "x" << height
              << " mime=" << mime << "\n";
  }

  void OnAudioVolumeChanged(float volume_db) override {
    std::cout << "[AirPlay] Volume: " << volume_db << " dB\n";
  }

  void OnError(status_t error, const std::string& detail) override {
    std::cerr << "[AirPlay] Error " << StatusToString(error) << ": " << detail
              << "\n";
  }
};

void PrintUsage(const char* argv0) {
  std::cout
      << "Usage: " << argv0 << " [options]\n"
      << "Options:\n"
      << "  --name <name>         Receiver name (default: AVE AirPlay)\n"
      << "  --port <port>         RTSP/HTTP control port (default: 7000)\n"
      << "  --hevc                Enable H.265/HEVC multi-codec capability\n"
      << "  --no-mdns             Disable DNS-SD mDNS advertising\n"
      << "  --no-display          Headless mode (no GTK window)\n"
      << "  --no-audio            Disable audio output\n"
      << "  --audio <auto|pulse|alsa>  Linux audio backend (default: auto)\n"
      << "  --dump-video <path>   Dump decrypted Annex-B video bitstream\n"
      << "  --help                Show this help\n";
}

}  // namespace

int main(int argc, char* argv[]) {
  AirPlayConfig config;
  config.device_name = "AVE AirPlay";
  config.server_port = kDefaultAirPlayPort;

  bool enable_display = true;
  bool enable_audio = true;
  std::string audio_backend = "auto";
  std::string dump_video_path;

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      PrintUsage(argv[0]);
      return 0;
    }
    if (arg == "--name" && i + 1 < argc) {
      config.device_name = argv[++i];
    } else if (arg == "--port" && i + 1 < argc) {
      config.server_port = static_cast<uint16_t>(std::atoi(argv[++i]));
    } else if (arg == "--hevc") {
      config.support_hevc = true;
    } else if (arg == "--no-mdns") {
      config.enable_mdns = false;
    } else if (arg == "--no-display") {
      enable_display = false;
    } else if (arg == "--no-audio") {
      enable_audio = false;
    } else if (arg == "--audio" && i + 1 < argc) {
      audio_backend = argv[++i];
    } else if (arg == "--dump-video" && i + 1 < argc) {
      dump_video_path = argv[++i];
    } else {
      std::cerr << "Unknown option: " << arg << "\n";
      PrintUsage(argv[0]);
      return 1;
    }
  }

  std::signal(SIGINT, SignalHandler);
  std::signal(SIGTERM, SignalHandler);

  // Single unified network SocketThread shared across mDNS, RTSP/HTTP server,
  // mirror TCP video, RAOP UDP audio/control, and NTP timing.
  auto network_thread = std::make_unique<ave::base::net::SocketThread>();
  network_thread->Start();
  config.io_thread = network_thread.get();

  // Optional shared MdnsManager created externally and injected into
  // AirPlaySink (so other services in the same process can share it).
  std::unique_ptr<ave::base::net::mdns::MdnsManager> shared_mdns;
  if (config.enable_mdns) {
    ave::base::net::mdns::MdnsManagerConfig mdns_cfg;
    mdns_cfg.io_thread = network_thread.get();
    shared_mdns = ave::base::net::mdns::MdnsManager::Create(mdns_cfg);
    if (shared_mdns &&
        shared_mdns->Initialize() == ave::base::net::mdns::MdnsError::kOk) {
      config.mdns_manager = shared_mdns.get();
    } else {
      shared_mdns.reset();
    }
  }

  config.codec_factory = std::make_shared<ave::media::DefaultCodecFactory>();

  std::unique_ptr<GtkVideoWindow> gtk_window;
  if (enable_display) {
    if (GtkVideoWindow::TryInitGtk(&argc, &argv)) {
      gtk_window = std::make_unique<GtkVideoWindow>("AVE AirPlay - " +
                                                    config.device_name);
      if (gtk_window->Create()) {
        gtk_window->SetStatusText("Waiting for AirPlay screen mirroring...");
        config.video_render = gtk_window->video_render();
        g_active_window = gtk_window.get();
      } else {
        std::cerr << "GTK window creation failed; falling back to headless\n";
        gtk_window.reset();
        enable_display = false;
      }
    } else {
      std::cerr << "GTK display init failed; falling back to headless mode\n";
      enable_display = false;
    }
  }
  if (!config.video_render) {
    config.video_render = std::make_shared<HeadlessVideoRender>();
  }

  if (enable_audio) {
    std::string chosen;
    config.audio_device = CreateLinuxAudioDevice(audio_backend, &chosen);
    if (config.audio_device) {
      std::cout << "[AirPlay] Audio output enabled (" << chosen << ")\n";
    } else {
      std::cerr << "[AirPlay] Warning: failed to initialize audio device\n";
    }
  }

  AirPlaySink sink;
  CliObserver observer;
  sink.SetObserver(&observer);

  status_t status = sink.Initialize(config);
  if (status != OK) {
    std::cerr << "AirPlaySink::Initialize failed: " << StatusToString(status)
              << "\n";
    if (shared_mdns) {
      shared_mdns->Deinitialize();
      shared_mdns.reset();
    }
    network_thread->Stop();
    return 1;
  }

  std::unique_ptr<BitstreamDumpListener> dumper;
  if (!dump_video_path.empty()) {
    dumper = std::make_unique<BitstreamDumpListener>(dump_video_path);
    sink.SetPipelineListener(dumper.get());
  }

  status = sink.Start();
  if (status != OK) {
    std::cerr << "AirPlaySink::Start failed: " << StatusToString(status)
              << "\n";
    sink.Shutdown();
    if (shared_mdns) {
      shared_mdns->Deinitialize();
      shared_mdns.reset();
    }
    network_thread->Stop();
    return 1;
  }

  std::cout << "[AirPlay] Receiver \"" << config.device_name
            << "\" ready on TCP port " << sink.server_port()
            << " (Ctrl+C to quit)\n";

  if (gtk_window) {
    gtk_window->RunMainLoop();
    g_active_window = nullptr;
  } else {
    while (!g_interrupted.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
  }

  const AirPlayMediaStats stats = sink.GetStats();
  std::cout << "[AirPlay] Summary: video_frames=" << stats.video_frames_demuxed
            << " decoded=" << stats.video_frames_decoded
            << " rendered=" << stats.video_frames_rendered
            << " audio_pkts=" << stats.audio_packets_received
            << " audio_decoded=" << stats.audio_frames_decoded << "\n";

  sink.Shutdown();
  if (shared_mdns) {
    shared_mdns->Deinitialize();
    shared_mdns.reset();
  }
  network_thread->Stop();
  return 0;
}
