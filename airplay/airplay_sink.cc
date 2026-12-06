/*
 * airplay_sink.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/airplay/airplay_sink.h"

#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cctype>
#include <string_view>
#include <utility>
#include <vector>

#include "base/logging.h"
#include "base/net/ip_address.h"
#include "base/task_util/default_task_runner_factory.h"

namespace ave {
namespace cast {
namespace airplay {

namespace {

bool IsAllZeroMac(const std::array<uint8_t, 6>& mac) {
  return std::ranges::all_of(mac, [](uint8_t b) { return b == 0; });
}

std::array<uint8_t, 6> GenerateLocalMac() {
  std::array<uint8_t, 6> mac{};
  if (RAND_bytes(mac.data(), static_cast<int>(mac.size())) != 1) {
    mac = {0x02, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
  }
  // Locally administered, unicast MAC address.
  mac[0] = static_cast<uint8_t>((mac[0] & 0xFEU) | 0x02U);
  return mac;
}

bool IsVirtualInterfaceName(std::string_view name) {
  static constexpr std::array<std::string_view, 10> kVirtualPrefixes = {
      "docker", "br-", "veth", "virbr", "lxc",
      "cni",    "tun", "tap",  "wg",    "tailscale",
  };
  return std::ranges::any_of(kVirtualPrefixes, [name](std::string_view pfx) {
    return name.starts_with(pfx);
  });
}

std::vector<base::net::IPAddress> DiscoverLocalIpv4Addresses() {
  std::vector<base::net::IPAddress> preferred;
  std::vector<base::net::IPAddress> fallback;

  ifaddrs* ifa_list = nullptr;
  if (::getifaddrs(&ifa_list) != 0 || ifa_list == nullptr) {
    return preferred;
  }

  for (ifaddrs* ifa = ifa_list; ifa != nullptr; ifa = ifa->ifa_next) {
    if (ifa->ifa_addr == nullptr || ifa->ifa_addr->sa_family != AF_INET) {
      continue;
    }
    const unsigned int flags = ifa->ifa_flags;
    if ((flags & IFF_UP) == 0 || (flags & IFF_RUNNING) == 0 ||
        (flags & IFF_LOOPBACK) != 0) {
      continue;
    }
    const auto* sin = reinterpret_cast<const sockaddr_in*>(ifa->ifa_addr);
    const base::net::IPAddress addr(sin->sin_addr);
    const std::string_view ifname =
        ifa->ifa_name != nullptr ? std::string_view(ifa->ifa_name) : "";
    if (!IsVirtualInterfaceName(ifname)) {
      preferred.push_back(addr);
    } else {
      fallback.push_back(addr);
    }
  }
  ::freeifaddrs(ifa_list);

  return !preferred.empty() ? preferred : fallback;
}

std::string MakeCleanMdnsHostName(const std::string& device_id_plain) {
  std::string lower = device_id_plain;
  std::ranges::transform(lower, lower.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return "ave-airplay-" + lower + ".local.";
}

}  // namespace

AirPlaySink::AirPlaySink() = default;

AirPlaySink::~AirPlaySink() {
  Shutdown();
}

status_t AirPlaySink::Initialize(const AirPlayConfig& config) {
  if (initialized_) {
    return OK;
  }

  config_ = config;
  hw_address_ = IsAllZeroMac(config_.hw_address) ? GenerateLocalMac()
                                                 : config_.hw_address;

  const status_t key_status = Ed25519KeyPair::Generate(&identity_);
  if (key_status != OK) {
    AVE_LOG(LS_ERROR) << "AirPlaySink: Ed25519 key generation failed";
    return key_status;
  }

  capabilities_ = std::make_unique<AirPlayCapabilities>(config_, hw_address_,
                                                        identity_.PublicKey());

  // Set up TaskRunnerFactory & control TaskRunner.
  if (config_.task_runner_factory != nullptr) {
    task_runner_factory_ = config_.task_runner_factory;
  } else {
    owned_task_runner_factory_ = base::CreateDefaultTaskRunnerFactory();
    task_runner_factory_ = owned_task_runner_factory_.get();
  }
  control_runner_ =
      std::make_unique<base::TaskRunner>(task_runner_factory_->CreateTaskRunner(
          "airplay_ctrl", base::TaskRunnerFactory::Priority::NORMAL));

  // Set up shared SocketThread (external or single internal reactor).
  if (config_.io_thread != nullptr) {
    io_thread_ = config_.io_thread;
  } else {
    owned_io_thread_ = std::make_unique<base::net::SocketThread>();
    owned_io_thread_->Start();
    io_thread_ = owned_io_thread_.get();
  }

  // Create media pipeline.
  AirPlayPipelineConfig pipe_cfg;
  pipe_cfg.task_runner_factory = task_runner_factory_;
  pipe_cfg.codec_factory = config_.codec_factory;
  pipe_cfg.video_render = config_.video_render;
  pipe_cfg.audio_device = config_.audio_device;
  pipe_cfg.freerun = config_.freerun;
  pipeline_ = std::make_unique<AirPlayPipeline>(std::move(pipe_cfg));

  // Create RTSP/HTTP server.
  AirPlayServer::Callbacks server_cbs;
  server_cbs.on_connected = [this](uint64_t conn_id,
                                   const base::net::SocketAddress& remote) {
    OnServerConnected(conn_id, remote);
  };
  server_cbs.on_request = [this](uint64_t conn_id,
                                 const base::net::SocketAddress& remote,
                                 AirPlayRequest req) {
    OnServerRequest(conn_id, remote, std::move(req));
  };
  server_cbs.on_disconnected = [this](uint64_t conn_id) {
    OnServerDisconnected(conn_id);
  };
  server_ = std::make_unique<AirPlayServer>(io_thread_, control_runner_.get(),
                                            std::move(server_cbs));

  // Initialize or attach shared mDNS manager if requested.
  if (config_.enable_mdns) {
    if (config_.mdns_manager != nullptr) {
      mdns_manager_ = config_.mdns_manager;
    } else {
      base::net::mdns::MdnsManagerConfig mdns_cfg;
      mdns_cfg.io_thread = io_thread_;
      mdns_cfg.task_runner_factory = task_runner_factory_;
      owned_mdns_manager_ = base::net::mdns::MdnsManager::Create(mdns_cfg);
      if (owned_mdns_manager_) {
        const auto err = owned_mdns_manager_->Initialize();
        if (err != base::net::mdns::MdnsError::kOk) {
          AVE_LOG(LS_WARNING)
              << "AirPlaySink: MdnsManager::Initialize failed ("
              << static_cast<int>(err) << "); continuing without mDNS";
          owned_mdns_manager_.reset();
        }
      }
      mdns_manager_ = owned_mdns_manager_.get();
    }
  }

  initialized_ = true;
  SetState(AirPlaySinkState::kIdle);
  AVE_LOG(LS_INFO) << "AirPlaySink initialized: name=\"" << config_.device_name
                   << "\" deviceid=" << capabilities_->DeviceIdColon()
                   << " features=" << capabilities_->FeaturesHexString();
  return OK;
}

status_t AirPlaySink::Start() {
  if (!initialized_) {
    return INVALID_OPERATION;
  }
  if (started_) {
    return OK;
  }

  status_t status = pipeline_->Start();
  if (status != OK) {
    return status;
  }

  status = server_->Start(config_.server_port);
  if (status != OK) {
    pipeline_->Stop();
    SetState(AirPlaySinkState::kError);
    return status;
  }

  if (config_.enable_mdns && mdns_manager_) {
    const status_t mdns_status = StartMdnsAdvertising();
    if (mdns_status != OK) {
      AVE_LOG(LS_WARNING)
          << "AirPlaySink: mDNS advertising failed; server still listening on "
             "port "
          << server_->local_port();
    }
  }

  started_ = true;
  SetState(AirPlaySinkState::kAdvertising);
  AVE_LOG(LS_INFO) << "AirPlaySink started on port " << server_->local_port();
  return OK;
}

void AirPlaySink::Stop() {
  if (!started_) {
    return;
  }
  started_ = false;
  SetState(AirPlaySinkState::kDisconnecting);

  StopMdnsAdvertising();

  if (server_) {
    server_->Stop();
  }

  if (control_runner_) {
    control_runner_->PostTaskAndWait([this]() {
      for (auto& kv : sessions_) {
        if (kv.second) {
          kv.second->Close();
        }
      }
      sessions_.clear();
      active_streaming_conn_id_ = 0;
    });
  }

  if (pipeline_) {
    pipeline_->Stop();
  }

  SetState(AirPlaySinkState::kIdle);
}

void AirPlaySink::Shutdown() {
  if (!initialized_) {
    return;
  }
  Stop();

  if (owned_mdns_manager_) {
    owned_mdns_manager_->Deinitialize();
    owned_mdns_manager_.reset();
  }
  mdns_manager_ = nullptr;

  server_.reset();
  pipeline_.reset();
  control_runner_.reset();

  if (owned_io_thread_) {
    owned_io_thread_->Stop();
    owned_io_thread_.reset();
  }
  io_thread_ = nullptr;
  owned_task_runner_factory_.reset();
  task_runner_factory_ = nullptr;
  capabilities_.reset();

  initialized_ = false;
  SetState(AirPlaySinkState::kUninitialized);
}

void AirPlaySink::Disconnect() {
  if (!started_ || !control_runner_) {
    return;
  }
  control_runner_->PostTaskAndWait([this]() {
    for (auto& kv : sessions_) {
      if (kv.second) {
        kv.second->Close();
      }
      if (server_) {
        server_->CloseConnection(kv.first);
      }
    }
    sessions_.clear();
    active_streaming_conn_id_ = 0;
  });
  SetState(AirPlaySinkState::kAdvertising);
}

void AirPlaySink::SetObserver(AirPlayObserver* observer) {
  std::scoped_lock lock(observer_mutex_);
  observer_ = observer;
}

void AirPlaySink::SetPipelineListener(AirPlayPipeline::Listener* listener) {
  if (pipeline_) {
    pipeline_->SetListener(listener);
  }
}

void AirPlaySink::SetVideoRender(
    std::shared_ptr<media::VideoRender> video_render) {
  config_.video_render = video_render;
  if (pipeline_) {
    pipeline_->SetVideoRender(std::move(video_render));
  }
}

void AirPlaySink::SetFreerun(bool freerun) {
  config_.freerun = freerun;
  if (pipeline_) {
    pipeline_->SetFreerun(freerun);
  }
}

bool AirPlaySink::freerun() const {
  return pipeline_ ? pipeline_->freerun() : config_.freerun;
}

AirPlayMediaStats AirPlaySink::GetStats() const {
  AirPlayMediaStats stats =
      pipeline_ ? pipeline_->GetStats() : AirPlayMediaStats{};
  stats.server_port = server_port();
  return stats;
}

void AirPlaySink::SetState(AirPlaySinkState new_state) {
  const AirPlaySinkState prev =
      state_.exchange(new_state, std::memory_order_acq_rel);
  if (prev == new_state) {
    return;
  }
  AirPlayObserver* obs = nullptr;
  {
    std::scoped_lock lock(observer_mutex_);
    obs = observer_;
  }
  if (obs != nullptr) {
    obs->OnStateChanged(new_state);
  }
}

status_t AirPlaySink::StartMdnsAdvertising() {
  if (!mdns_manager_ || !server_ || !capabilities_) {
    return INVALID_OPERATION;
  }

  const uint16_t port = server_->local_port();
  const std::string host_name =
      MakeCleanMdnsHostName(capabilities_->DeviceIdPlain());
  const std::vector<base::net::IPAddress> local_addrs =
      DiscoverLocalIpv4Addresses();
  if (!local_addrs.empty()) {
    AVE_LOG(LS_INFO) << "AirPlaySink mDNS advertising host=" << host_name
                     << " ip=" << local_addrs.front().ToString()
                     << " port=" << port;
  } else {
    AVE_LOG(LS_WARNING)
        << "AirPlaySink mDNS: no active non-loopback IPv4 interface found";
  }

  base::net::mdns::MdnsServiceInfo airplay_info;
  airplay_info.service_name = capabilities_->AirPlayServiceName();
  airplay_info.service_type = "_airplay._tcp.";
  airplay_info.domain = "local.";
  airplay_info.host_name = host_name;
  airplay_info.addresses = local_addrs;
  airplay_info.port = port;
  airplay_info.txt_records = capabilities_->BuildAirPlayTxtMap();
  airplay_info.network_scope =
      base::net::mdns::MdnsNetworkScope::AllInterfaces();

  base::net::mdns::MdnsRegistrationCallbacks airplay_cbs;
  airplay_cbs.on_registered = [](const base::net::mdns::MdnsServiceInfo& info) {
    AVE_LOG(LS_INFO) << "AirPlaySink mDNS registered " << info.service_name
                     << "." << info.service_type << " port=" << info.port;
  };
  airplay_cbs.on_registration_failed =
      [](const base::net::mdns::MdnsServiceInfo& info,
         base::net::mdns::MdnsError err) {
        AVE_LOG(LS_WARNING)
            << "AirPlaySink mDNS registration failed for " << info.service_type
            << " err=" << static_cast<int>(err);
      };
  airplay_cbs.on_unregistered =
      [](const base::net::mdns::MdnsServiceInfo& info) {
        AVE_LOG(LS_INFO) << "AirPlaySink mDNS unregistered "
                         << info.service_name << "." << info.service_type;
      };
  airplay_cbs.on_unregistration_failed =
      [](const base::net::mdns::MdnsServiceInfo& info,
         base::net::mdns::MdnsError err) {
        AVE_LOG(LS_WARNING)
            << "AirPlaySink mDNS unregistration failed for "
            << info.service_type << " err=" << static_cast<int>(err);
      };

  const auto ap_err = mdns_manager_->RegisterService(
      std::move(airplay_info), std::move(airplay_cbs), &airplay_reg_);
  if (ap_err != base::net::mdns::MdnsError::kOk) {
    AVE_LOG(LS_WARNING) << "AirPlaySink failed to register _airplay._tcp: "
                        << static_cast<int>(ap_err);
    return UNKNOWN_ERROR;
  }

  base::net::mdns::MdnsServiceInfo raop_info;
  raop_info.service_name = capabilities_->RaopServiceName();
  raop_info.service_type = "_raop._tcp.";
  raop_info.domain = "local.";
  raop_info.host_name = host_name;
  raop_info.addresses = local_addrs;
  raop_info.port = port;
  raop_info.txt_records = capabilities_->BuildRaopTxtMap();
  raop_info.network_scope = base::net::mdns::MdnsNetworkScope::AllInterfaces();

  base::net::mdns::MdnsRegistrationCallbacks raop_cbs;
  raop_cbs.on_registered = [](const base::net::mdns::MdnsServiceInfo& info) {
    AVE_LOG(LS_INFO) << "AirPlaySink mDNS registered " << info.service_name
                     << "." << info.service_type << " port=" << info.port;
  };
  raop_cbs.on_registration_failed =
      [](const base::net::mdns::MdnsServiceInfo& info,
         base::net::mdns::MdnsError err) {
        AVE_LOG(LS_WARNING)
            << "AirPlaySink mDNS registration failed for " << info.service_type
            << " err=" << static_cast<int>(err);
      };
  raop_cbs.on_unregistered = [](const base::net::mdns::MdnsServiceInfo& info) {
    AVE_LOG(LS_INFO) << "AirPlaySink mDNS unregistered " << info.service_name
                     << "." << info.service_type;
  };
  raop_cbs.on_unregistration_failed =
      [](const base::net::mdns::MdnsServiceInfo& info,
         base::net::mdns::MdnsError err) {
        AVE_LOG(LS_WARNING)
            << "AirPlaySink mDNS unregistration failed for "
            << info.service_type << " err=" << static_cast<int>(err);
      };

  const auto raop_err = mdns_manager_->RegisterService(
      std::move(raop_info), std::move(raop_cbs), &raop_reg_);
  if (raop_err != base::net::mdns::MdnsError::kOk) {
    AVE_LOG(LS_WARNING) << "AirPlaySink failed to register _raop._tcp: "
                        << static_cast<int>(raop_err);
    return UNKNOWN_ERROR;
  }

  return OK;
}

void AirPlaySink::StopMdnsAdvertising() {
  if (raop_reg_) {
    raop_reg_->Stop();
    raop_reg_.reset();
  }
  if (airplay_reg_) {
    airplay_reg_->Stop();
    airplay_reg_.reset();
  }
}

void AirPlaySink::OnServerConnected(
    uint64_t conn_id,
    const base::net::SocketAddress& remote_addr) {
  AirPlaySession::Callbacks cbs;
  cbs.on_state_changed = [this](AirPlaySinkState st) { SetState(st); };
  cbs.on_client_connected = [this, conn_id](const AirPlayClientInfo& info) {
    // Replace any previous streaming session cleanly.
    if (active_streaming_conn_id_ != 0 &&
        active_streaming_conn_id_ != conn_id) {
      const auto prev = sessions_.find(active_streaming_conn_id_);
      if (prev != sessions_.end() && prev->second) {
        prev->second->Close();
      }
      if (server_) {
        server_->CloseConnection(active_streaming_conn_id_);
      }
      sessions_.erase(active_streaming_conn_id_);
    }
    active_streaming_conn_id_ = conn_id;

    AirPlayObserver* obs = nullptr;
    {
      std::scoped_lock lock(observer_mutex_);
      obs = observer_;
    }
    if (obs != nullptr) {
      obs->OnClientConnected(info);
    }
  };
  cbs.on_client_disconnected = [this, conn_id](const AirPlayClientInfo& info) {
    if (active_streaming_conn_id_ == conn_id) {
      active_streaming_conn_id_ = 0;
    }
    AirPlayObserver* obs = nullptr;
    {
      std::scoped_lock lock(observer_mutex_);
      obs = observer_;
    }
    if (obs != nullptr) {
      obs->OnClientDisconnected(info);
    }
    if (started_ && active_streaming_conn_id_ == 0) {
      SetState(AirPlaySinkState::kAdvertising);
    }
  };
  cbs.on_video_format_changed = [this](int width, int height,
                                       const std::string& mime) {
    AirPlayObserver* obs = nullptr;
    {
      std::scoped_lock lock(observer_mutex_);
      obs = observer_;
    }
    if (obs != nullptr) {
      obs->OnVideoFormatChanged(width, height, mime);
    }
  };
  cbs.on_volume_changed = [this](float volume_db) {
    AirPlayObserver* obs = nullptr;
    {
      std::scoped_lock lock(observer_mutex_);
      obs = observer_;
    }
    if (obs != nullptr) {
      obs->OnAudioVolumeChanged(volume_db);
    }
  };

  sessions_[conn_id] = std::make_unique<AirPlaySession>(
      conn_id, remote_addr, config_, capabilities_.get(), &identity_,
      io_thread_, task_runner_factory_, pipeline_.get(), std::move(cbs));
}

void AirPlaySink::OnServerRequest(uint64_t conn_id,
                                  const base::net::SocketAddress& remote_addr,
                                  AirPlayRequest request) {
  auto it = sessions_.find(conn_id);
  if (it == sessions_.end()) {
    OnServerConnected(conn_id, remote_addr);
    it = sessions_.find(conn_id);
  }
  if (it == sessions_.end() || !it->second) {
    return;
  }

  AirPlayResponse resp = it->second->HandleRequest(request);
  const bool should_close = resp.close_connection;
  if (server_) {
    server_->SendResponse(conn_id, std::move(resp));
  }
  if (should_close) {
    sessions_.erase(conn_id);
  }
}

void AirPlaySink::OnServerDisconnected(uint64_t conn_id) {
  const auto it = sessions_.find(conn_id);
  if (it != sessions_.end()) {
    if (it->second) {
      it->second->Close();
    }
    sessions_.erase(it);
  }
}

}  // namespace airplay
}  // namespace cast
}  // namespace ave
