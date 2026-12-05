/*
 * miracast_sink.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/miracast/miracast_sink.h"

#include <utility>

#include "base/logging.h"
#include "base/net/socket_thread.h"
#include "base/task_util/default_task_runner_factory.h"
#include "base/task_util/task_runner.h"

namespace ave {
namespace cast {
namespace miracast {

MiracastSink::MiracastSink(MiracastConfig config)
    : MiracastSink(std::move(config), nullptr) {}

MiracastSink::MiracastSink(MiracastConfig config,
                           std::unique_ptr<base::WifiP2pManager> p2p_manager)
    : config_(std::move(config)),
      alive_(std::make_shared<std::atomic<bool>>(false)),
      injected_p2p_manager_(std::move(p2p_manager)),
      freerun_snapshot_(config_.freerun) {}

MiracastSink::~MiracastSink() {
  Shutdown();
}

void MiracastSink::EnsureThreadsInitialized() {
  if (!io_thread_) {
    if (config_.io_thread) {
      io_thread_ = config_.io_thread;
    } else {
      owned_io_thread_ = std::make_unique<base::net::SocketThread>();
      owned_io_thread_->Start();
      io_thread_ = owned_io_thread_.get();
    }
  }
  if (!task_runner_factory_) {
    if (config_.task_runner_factory) {
      task_runner_factory_ = config_.task_runner_factory;
    } else {
      owned_task_runner_factory_ = base::CreateDefaultTaskRunnerFactory();
      task_runner_factory_ = owned_task_runner_factory_.get();
    }
  }
  if (!control_runner_) {
    control_runner_ = std::make_unique<base::TaskRunner>(
        task_runner_factory_->CreateTaskRunner(
            "miracast_ctrl", base::TaskRunnerFactory::Priority::NORMAL));
  }
  alive_->store(true);
}

void MiracastSink::ReleaseThreads() {
  alive_->store(false);
  control_runner_.reset();
  if (owned_io_thread_) {
    owned_io_thread_->Stop();
    owned_io_thread_.reset();
  }
  io_thread_ = nullptr;
  owned_task_runner_factory_.reset();
  task_runner_factory_ = nullptr;
}

void MiracastSink::RunOnControlThreadSync(std::function<void()> task) {
  if (!control_runner_) {
    task();
    return;
  }
  if (control_runner_->IsCurrent()) {
    task();
  } else {
    control_runner_->PostTaskAndWait(std::move(task));
  }
}

status_t MiracastSink::Initialize() {
  if (initialized_) {
    return OK;
  }

  EnsureThreadsInitialized();

  status_t err = OK;
  RunOnControlThreadSync([this, &err]() {
    if (injected_p2p_manager_) {
      p2p_manager_ = std::move(injected_p2p_manager_);
    } else {
      base::WifiP2pConfig p2p_cfg = config_.p2p_config;
      p2p_cfg.event_thread = io_thread_;
      p2p_cfg.callback_runner = control_runner_.get();
      p2p_manager_ = base::WifiP2pManager::Create(p2p_cfg);
    }

    if (!p2p_manager_) {
      AVE_LOG(LS_ERROR) << "MiracastSink: failed to create WifiP2pManager";
      err = NO_INIT;
      return;
    }

    p2p_manager_->SetObserver(this);
    err = p2p_manager_->Initialize();
    if (err != OK) {
      AVE_LOG(LS_ERROR) << "MiracastSink: WifiP2pManager::Initialize failed: "
                        << StatusToString(err);
      p2p_manager_->SetObserver(nullptr);
      p2p_manager_.reset();
      return;
    }

    if (!config_.device_name.empty()) {
      status_t name_err = p2p_manager_->SetDeviceName(config_.device_name);
      if (name_err != OK && name_err != NOT_SUPPORTED) {
        AVE_LOG(LS_WARNING) << "MiracastSink: SetDeviceName failed: "
                            << StatusToString(name_err);
      }
    }

    status_t wfd_err =
        PublishWfdAvailabilityOnThread(/*session_available=*/true);
    if (wfd_err != OK) {
      AVE_LOG(LS_WARNING) << "MiracastSink: SetWfdSubelements returned "
                          << StatusToString(wfd_err);
    }

    initialized_ = true;
    TransitionStateOnThread(MiracastSinkState::kIdle);
  });

  if (err != OK) {
    ReleaseThreads();
  }
  return err;
}

void MiracastSink::Shutdown() {
  if (!control_runner_) {
    return;
  }

  RunOnControlThreadSync([this]() {
    observer_ = nullptr;
    started_ = false;
    p2p_connected_ = false;
    p2p_listening_ = false;
    p2p_discovering_ = false;

    TeardownSessionAndPipelineOnThread();

    if (p2p_manager_) {
      p2p_manager_->SetObserver(nullptr);
      p2p_manager_->SetWfdSubelements({});
      p2p_manager_->Shutdown();
      p2p_manager_.reset();
    }

    initialized_ = false;
    peers_.clear();
    {
      std::scoped_lock lock(snapshot_mutex_);
      peers_snapshot_.clear();
      negotiated_params_snapshot_.reset();
      state_snapshot_ = MiracastSinkState::kUninitialized;
    }
    state_ = MiracastSinkState::kUninitialized;
  });

  {
    std::scoped_lock lock(media_sink_mutex_);
    media_sink_ = nullptr;
  }

  ReleaseThreads();
}

status_t MiracastSink::Start() {
  if (!initialized_ || !control_runner_) {
    return NO_INIT;
  }
  status_t err = OK;
  RunOnControlThreadSync([this, &err]() {
    if (!p2p_manager_) {
      err = NO_INIT;
      return;
    }
    PublishWfdAvailabilityOnThread(/*session_available=*/true);

    status_t listen_err = p2p_manager_->StartListen();
    if (listen_err == OK) {
      p2p_listening_ = true;
    } else if (listen_err != NOT_SUPPORTED) {
      AVE_LOG(LS_WARNING) << "MiracastSink: StartListen failed: "
                          << StatusToString(listen_err);
    }

    status_t disc_err = OK;
    if (config_.enable_active_discovery) {
      disc_err = p2p_manager_->StartDiscovery();
      if (disc_err == OK) {
        p2p_discovering_ = true;
      } else {
        AVE_LOG(LS_WARNING) << "MiracastSink: StartDiscovery failed: "
                            << StatusToString(disc_err);
      }
    }

    if ((listen_err != OK && listen_err != NOT_SUPPORTED) && (disc_err != OK)) {
      err = disc_err;
      return;
    }

    started_ = true;
    TransitionStateOnThread(MiracastSinkState::kDiscovering);
    err = OK;
  });
  return err;
}

status_t MiracastSink::Stop() {
  if (!initialized_ || !control_runner_) {
    return NO_INIT;
  }
  status_t err = OK;
  RunOnControlThreadSync([this, &err]() {
    started_ = false;
    TeardownSessionAndPipelineOnThread();

    if (p2p_manager_) {
      p2p_manager_->StopDiscovery();
      p2p_manager_->StopListen();
      p2p_discovering_ = false;
      p2p_listening_ = false;
      if (p2p_connected_) {
        p2p_manager_->Disconnect();
        p2p_connected_ = false;
      }
      PublishWfdAvailabilityOnThread(/*session_available=*/false);
    }

    TransitionStateOnThread(MiracastSinkState::kIdle);
    err = OK;
  });
  return err;
}

status_t MiracastSink::Connect(const std::string& peer_address) {
  if (!initialized_ || !control_runner_) {
    return NO_INIT;
  }
  if (peer_address.empty()) {
    return BAD_VALUE;
  }
  status_t err = OK;
  RunOnControlThreadSync([this, &peer_address, &err]() {
    if (!p2p_manager_) {
      err = NO_INIT;
      return;
    }
    base::WifiP2pConnectConfig cfg;
    cfg.peer_address = peer_address;
    cfg.wps_method = base::WifiP2pWpsMethod::kPbc;
    err = p2p_manager_->Connect(cfg);
    if (err == OK) {
      TransitionStateOnThread(MiracastSinkState::kP2pConnecting);
    }
  });
  return err;
}

status_t MiracastSink::AcceptConnection(const std::string& peer_address,
                                        const std::string& pin) {
  if (!initialized_ || !control_runner_) {
    return NO_INIT;
  }
  status_t err = OK;
  RunOnControlThreadSync([this, &peer_address, &pin, &err]() {
    if (!p2p_manager_) {
      err = NO_INIT;
      return;
    }
    err = p2p_manager_->AcceptConnection(peer_address, pin);
    if (err == OK) {
      TransitionStateOnThread(MiracastSinkState::kP2pConnecting);
    }
  });
  return err;
}

status_t MiracastSink::Disconnect() {
  if (!initialized_ || !control_runner_) {
    return NO_INIT;
  }
  status_t err = OK;
  RunOnControlThreadSync([this, &err]() {
    TransitionStateOnThread(MiracastSinkState::kDisconnecting);
    if (session_) {
      session_->Teardown();
    }
    TeardownSessionAndPipelineOnThread();
    if (p2p_manager_ && p2p_connected_) {
      err = p2p_manager_->Disconnect();
      p2p_connected_ = false;
    }
    PublishWfdAvailabilityOnThread(/*session_available=*/started_);
    if (started_) {
      ResumeP2pListenOnThread();
    }
    TransitionStateOnThread(started_ ? MiracastSinkState::kDiscovering
                                     : MiracastSinkState::kIdle);
  });
  return err;
}

status_t MiracastSink::StartSessionDirect(const std::string& peer_ip,
                                          uint16_t rtsp_port) {
  if (peer_ip.empty() || rtsp_port == 0) {
    return BAD_VALUE;
  }
  if (!control_runner_) {
    EnsureThreadsInitialized();
    initialized_ = true;
  }
  status_t err = OK;
  RunOnControlThreadSync([this, &peer_ip, rtsp_port, &err]() {
    err = StartSessionAndPipelineOnThread(peer_ip, rtsp_port);
  });
  return err;
}

status_t MiracastSink::RequestIdr() {
  if (!initialized_ || !control_runner_) {
    return NO_INIT;
  }
  status_t err = INVALID_OPERATION;
  RunOnControlThreadSync([this, &err]() {
    if (session_) {
      err = session_->RequestIdr();
    }
  });
  return err;
}

status_t MiracastSink::Pause() {
  if (!initialized_ || !control_runner_) {
    return NO_INIT;
  }
  status_t err = INVALID_OPERATION;
  RunOnControlThreadSync([this, &err]() {
    if (session_) {
      err = session_->Pause();
    }
  });
  return err;
}

status_t MiracastSink::Resume() {
  if (!initialized_ || !control_runner_) {
    return NO_INIT;
  }
  status_t err = INVALID_OPERATION;
  RunOnControlThreadSync([this, &err]() {
    if (session_) {
      err = session_->Resume();
    }
  });
  return err;
}

void MiracastSink::SetObserver(MiracastObserver* observer) {
  RunOnControlThreadSync([this, observer]() { observer_ = observer; });
}

void MiracastSink::SetMediaSink(MiracastPipeline::Listener* sink) {
  std::scoped_lock lock(media_sink_mutex_);
  media_sink_ = sink;
}

void MiracastSink::SetCodecFactory(
    std::shared_ptr<media::CodecFactory> codec_factory) {
  RunOnControlThreadSync([this, factory = std::move(codec_factory)]() mutable {
    config_.codec_factory = std::move(factory);
  });
}

void MiracastSink::SetVideoRender(
    std::shared_ptr<media::VideoRender> video_render) {
  RunOnControlThreadSync([this, render = std::move(video_render)]() mutable {
    if (config_.video_render == render) {
      return;
    }
    config_.video_render = render;
    if (pipeline_) {
      pipeline_->SetVideoRender(std::move(render));
      if (session_ && config_.video_render) {
        // Request an IDR so the newly bound surface starts rendering
        // immediately without waiting for the next periodic keyframe.
        session_->RequestIdr();
      }
    }
  });
}

void MiracastSink::SetAudioDevice(
    std::shared_ptr<media::AudioDevice> audio_device) {
  RunOnControlThreadSync([this, device = std::move(audio_device)]() mutable {
    config_.audio_device = std::move(device);
  });
}

void MiracastSink::SetFreerun(bool freerun) {
  RunOnControlThreadSync([this, freerun]() {
    config_.freerun = freerun;
    {
      std::scoped_lock lock(snapshot_mutex_);
      freerun_snapshot_ = freerun;
    }
    if (pipeline_) {
      pipeline_->SetFreerun(freerun);
    }
  });
}

bool MiracastSink::freerun() const {
  std::scoped_lock lock(snapshot_mutex_);
  return freerun_snapshot_;
}

MiracastSinkState MiracastSink::GetState() const {
  std::scoped_lock lock(snapshot_mutex_);
  return state_snapshot_;
}

std::vector<MiracastPeer> MiracastSink::GetPeers() const {
  std::scoped_lock lock(snapshot_mutex_);
  return peers_snapshot_;
}

std::optional<WfdSessionParameters> MiracastSink::GetNegotiatedParameters()
    const {
  std::scoped_lock lock(snapshot_mutex_);
  return negotiated_params_snapshot_;
}

MiracastMediaStats MiracastSink::GetMediaStats() const {
  if (pipeline_) {
    return pipeline_->GetStats();
  }
  return {};
}

base::WifiP2pLocalDevice MiracastSink::GetLocalDevice() const {
  if (p2p_manager_) {
    return p2p_manager_->GetLocalDevice();
  }
  return {};
}

// --- WifiP2pObserver (control_thread_) ---

void MiracastSink::OnPeersChanged(const std::vector<base::WifiP2pPeer>& peers) {
  std::vector<MiracastPeer> converted;
  converted.reserve(peers.size());

  for (const auto& p : peers) {
    MiracastPeer mp;
    mp.device_address = p.device_address;
    mp.device_name = p.device_name;
    WfdDeviceInfo info;
    if (WfdDeviceInfo::ParseSubelements(p.wfd_subelements, &info) == OK) {
      mp.has_wfd = true;
      mp.is_wfd_source = info.IsSource();
      mp.wfd_info = info;
    }
    converted.push_back(std::move(mp));
  }

  peers_ = converted;
  {
    std::scoped_lock lock(snapshot_mutex_);
    peers_snapshot_ = peers_;
  }
  if (observer_) {
    observer_->OnPeersChanged(peers_);
  }
}

void MiracastSink::OnConnectionRequested(
    const base::WifiP2pConnectionRequest& request) {
  AVE_LOG(LS_INFO) << "MiracastSink: inbound P2P connection request from "
                   << request.peer_address << " (" << request.peer_name << ")";
  if (observer_) {
    observer_->OnConnectionRequested(request);
  }
  if (config_.auto_accept_connections &&
      request.wps_method == base::WifiP2pWpsMethod::kPbc && p2p_manager_) {
    status_t err = p2p_manager_->AcceptConnection(request.peer_address);
    if (err == OK) {
      TransitionStateOnThread(MiracastSinkState::kP2pConnecting);
    } else if (err != NOT_SUPPORTED) {
      AVE_LOG(LS_WARNING) << "MiracastSink: auto AcceptConnection failed: "
                          << StatusToString(err);
    }
  }
}

void MiracastSink::OnGroupStarted(const base::WifiP2pGroup& group) {
  AVE_LOG(LS_INFO) << "MiracastSink: P2P group formed iface="
                   << group.interface_name << " role="
                   << base::net::wifi_p2p::WifiP2pGroupRoleToString(group.role);
  p2p_connected_ = true;
  PauseP2pListenOnThread();
  TransitionStateOnThread(MiracastSinkState::kP2pConnecting);
}

void MiracastSink::OnConnectionReady(
    const base::WifiP2pConnection& connection) {
  p2p_connected_ = true;
  PauseP2pListenOnThread();
  const uint16_t rtsp_port =
      ResolvePeerRtspPortOnThread(connection.peer_device_address);
  AVE_LOG(LS_INFO) << "MiracastSink: P2P IP ready local=" << connection.local_ip
                   << " peer=" << connection.peer_ip
                   << " rtsp_port=" << rtsp_port;

  // Mark Sink session unavailable while busy with an active Miracast Source.
  PublishWfdAvailabilityOnThread(/*session_available=*/false);

  status_t err = StartSessionAndPipelineOnThread(connection.peer_ip, rtsp_port);
  if (err != OK) {
    NotifyErrorOnThread(err, "Failed to start Miracast session/pipeline");
  }
}

void MiracastSink::OnDisconnected() {
  AVE_LOG(LS_INFO) << "MiracastSink: P2P disconnected";
  p2p_connected_ = false;
  TeardownSessionAndPipelineOnThread();

  if (started_ && p2p_manager_) {
    PublishWfdAvailabilityOnThread(/*session_available=*/true);
    ResumeP2pListenOnThread();
    TransitionStateOnThread(MiracastSinkState::kDiscovering);
  } else {
    TransitionStateOnThread(MiracastSinkState::kIdle);
  }
}

void MiracastSink::OnError(status_t error) {
  AVE_LOG(LS_ERROR) << "MiracastSink: WifiP2pManager error: "
                    << StatusToString(error);
  NotifyErrorOnThread(error, "Wi-Fi P2P error");
  // If the Sink is still started and no active P2P group remains, re-enter
  // P2P listen so Sources can immediately retry without restarting the Sink.
  if (started_ && !p2p_connected_ && p2p_manager_) {
    PublishWfdAvailabilityOnThread(/*session_available=*/true);
    ResumeP2pListenOnThread();
    TransitionStateOnThread(MiracastSinkState::kDiscovering);
  }
}

// --- MiracastSession::Listener (control_thread_) ---

void MiracastSink::OnSessionStateChanged(MiracastSessionState state) {
  switch (state) {
    case MiracastSessionState::kConnecting:
    case MiracastSessionState::kConnected:
    case MiracastSessionState::kNegotiating:
    case MiracastSessionState::kSetup:
      TransitionStateOnThread(MiracastSinkState::kRtspNegotiating);
      break;
    case MiracastSessionState::kPlaying:
      TransitionStateOnThread(MiracastSinkState::kStreaming);
      break;
    case MiracastSessionState::kPaused:
      TransitionStateOnThread(MiracastSinkState::kPaused);
      break;
    case MiracastSessionState::kTeardown:
      TransitionStateOnThread(MiracastSinkState::kDisconnecting);
      break;
    case MiracastSessionState::kStopped:
    case MiracastSessionState::kIdle:
    case MiracastSessionState::kError:
      break;
  }
}

void MiracastSink::OnParametersNegotiated(const WfdSessionParameters& params) {
  {
    std::scoped_lock lock(snapshot_mutex_);
    negotiated_params_snapshot_ = params;
  }
  if (observer_) {
    observer_->OnParametersNegotiated(params);
  }
}

void MiracastSink::OnTransportNegotiated(const WfdTransportInfo& transport) {
  AVE_LOG(LS_INFO) << "MiracastSink: RTP transport negotiated client_port="
                   << transport.client_rtp_port
                   << " server_port=" << transport.server_rtp_port;
}

void MiracastSink::OnStandbyRequested() {
  AVE_LOG(LS_INFO) << "MiracastSink: Source requested standby";
}

void MiracastSink::OnSessionError(status_t error, const std::string& detail) {
  AVE_LOG(LS_ERROR) << "MiracastSink: session error=" << StatusToString(error)
                    << " detail=" << detail;
  TeardownSessionAndPipelineOnThread();
  NotifyErrorOnThread(error, detail);
  if (p2p_manager_ && p2p_connected_) {
    p2p_manager_->Disconnect();
  } else if (started_ && p2p_manager_) {
    PublishWfdAvailabilityOnThread(/*session_available=*/true);
    ResumeP2pListenOnThread();
    TransitionStateOnThread(MiracastSinkState::kDiscovering);
  }
}

void MiracastSink::OnSessionClosed() {
  AVE_LOG(LS_INFO) << "MiracastSink: RTSP session closed";
  TeardownSessionAndPipelineOnThread();
  if (p2p_manager_ && p2p_connected_) {
    p2p_manager_->Disconnect();
  } else {
    if (started_) {
      PublishWfdAvailabilityOnThread(/*session_available=*/true);
      ResumeP2pListenOnThread();
    }
    TransitionStateOnThread(started_ ? MiracastSinkState::kDiscovering
                                     : MiracastSinkState::kIdle);
  }
}

// --- MiracastPipeline::Listener (demux_runner_) ---

void MiracastSink::OnPacketLoss(uint32_t lost_packets) {
  if (config_.auto_request_idr_on_packet_loss && control_runner_ &&
      alive_->load()) {
    auto alive = alive_;
    control_runner_->PostTask([this, alive]() {
      if (!alive->load()) {
        return;
      }
      if (session_) {
        session_->RequestIdr();
      }
    });
  }
  std::scoped_lock lock(media_sink_mutex_);
  if (media_sink_) {
    media_sink_->OnPacketLoss(lost_packets);
  }
}

void MiracastSink::OnTsPacket(const uint8_t* ts_packet, size_t size) {
  std::scoped_lock lock(media_sink_mutex_);
  if (media_sink_) {
    media_sink_->OnTsPacket(ts_packet, size);
  }
}

void MiracastSink::OnVideoFormatChanged(
    const std::shared_ptr<media::MediaMeta>& format) {
  std::scoped_lock lock(media_sink_mutex_);
  if (media_sink_) {
    media_sink_->OnVideoFormatChanged(format);
  }
}

void MiracastSink::OnAudioFormatChanged(
    const std::shared_ptr<media::MediaMeta>& format) {
  std::scoped_lock lock(media_sink_mutex_);
  if (media_sink_) {
    media_sink_->OnAudioFormatChanged(format);
  }
}

void MiracastSink::OnVideoFrame(
    const std::shared_ptr<media::MediaFrame>& frame) {
  std::scoped_lock lock(media_sink_mutex_);
  if (media_sink_) {
    media_sink_->OnVideoFrame(frame);
  }
}

void MiracastSink::OnAudioFrame(
    const std::shared_ptr<media::MediaFrame>& frame) {
  std::scoped_lock lock(media_sink_mutex_);
  if (media_sink_) {
    media_sink_->OnAudioFrame(frame);
  }
}

void MiracastSink::OnPipelineError(status_t error) {
  if (control_runner_ && alive_->load()) {
    auto alive = alive_;
    control_runner_->PostTask([this, alive, error]() {
      if (!alive->load()) {
        return;
      }
      NotifyErrorOnThread(error, "Media pipeline error");
    });
  }
  std::scoped_lock lock(media_sink_mutex_);
  if (media_sink_) {
    media_sink_->OnPipelineError(error);
  }
}

// --- Internal helpers (control_thread_) ---

status_t MiracastSink::PublishWfdAvailabilityOnThread(bool session_available) {
  if (!p2p_manager_) {
    return NO_INIT;
  }
  WfdDeviceInfo info = config_.wfd_device_info;
  info.session_available = session_available;
  return p2p_manager_->SetWfdSubelements(info.SerializeSubelements());
}

void MiracastSink::PauseP2pListenOnThread() {
  if (!p2p_manager_) {
    return;
  }
  // Stop P2P listen/discovery while an active P2P group is streaming so
  // single-radio Wi-Fi hardware does not periodically hop off the 5GHz
  // streaming channel onto 2.4GHz for extended-listen remain-on-channel.
  if (p2p_discovering_) {
    p2p_manager_->StopDiscovery();
    p2p_discovering_ = false;
  }
  if (p2p_listening_) {
    p2p_manager_->StopListen();
    p2p_listening_ = false;
  }
}

void MiracastSink::ResumeP2pListenOnThread() {
  if (!p2p_manager_) {
    return;
  }
  if (!p2p_listening_ && p2p_manager_->StartListen() == OK) {
    p2p_listening_ = true;
  }
  if (config_.enable_active_discovery && !p2p_discovering_ &&
      p2p_manager_->StartDiscovery() == OK) {
    p2p_discovering_ = true;
  }
}

status_t MiracastSink::StartSessionAndPipelineOnThread(
    const std::string& peer_ip,
    uint16_t rtsp_port) {
  TeardownSessionAndPipelineOnThread();

  // 1. Bind UDP RTP pipeline first so we know the exact local RTP port to
  //    report in M3 wfd_client_rtp_ports and M6 SETUP Transport.
  MiracastPipelineConfig pipe_cfg = config_.pipeline_config;
  pipe_cfg.rtp_port = config_.rtp_port;
  pipe_cfg.io_thread = io_thread_;
  pipe_cfg.task_runner_factory = task_runner_factory_;
  if (config_.codec_factory) {
    pipe_cfg.codec_factory = config_.codec_factory;
  }
  if (config_.video_render) {
    pipe_cfg.video_render = config_.video_render;
  }
  if (config_.audio_device) {
    pipe_cfg.audio_device = config_.audio_device;
  }
  pipe_cfg.freerun = config_.freerun;

  pipeline_ = std::make_unique<MiracastPipeline>(pipe_cfg);
  pipeline_->SetListener(this);
  status_t pipe_err = pipeline_->Start();
  if (pipe_err != OK) {
    pipeline_->SetListener(nullptr);
    pipeline_.reset();
    return pipe_err;
  }

  const uint16_t bound_rtp_port = pipeline_->local_rtp_port();

  // 2. Create and start RTSP MiracastSession (socket I/O on io_thread_,
  //    RTSP state machine and callbacks on control_runner_).
  MiracastSessionConfig sess_cfg = config_.session_config;
  sess_cfg.capabilities = config_.capabilities;
  sess_cfg.capabilities.rtp_port0 = bound_rtp_port;
  sess_cfg.io_thread = io_thread_;
  sess_cfg.control_runner = control_runner_.get();
  sess_cfg.task_runner_factory = task_runner_factory_;

  session_ = std::make_unique<MiracastSession>(sess_cfg);
  session_->SetListener(this);
  TransitionStateOnThread(MiracastSinkState::kRtspNegotiating);

  status_t sess_err = session_->Start(peer_ip, rtsp_port);
  if (sess_err != OK) {
    TeardownSessionAndPipelineOnThread();
    return sess_err;
  }
  return OK;
}

void MiracastSink::TeardownSessionAndPipelineOnThread() {
  if (session_) {
    session_->SetListener(nullptr);
    session_->Stop();
    session_.reset();
  }
  if (pipeline_) {
    pipeline_->SetListener(nullptr);
    pipeline_->Stop();
    pipeline_.reset();
  }
  {
    std::scoped_lock lock(snapshot_mutex_);
    negotiated_params_snapshot_.reset();
  }
}

uint16_t MiracastSink::ResolvePeerRtspPortOnThread(
    const std::string& peer_device_address) {
  std::string normalized;
  const bool has_norm = base::net::wifi_p2p::NormalizeMacAddress(
      peer_device_address, &normalized);

  for (const auto& peer : peers_) {
    std::string peer_norm;
    const bool peer_ok = base::net::wifi_p2p::NormalizeMacAddress(
        peer.device_address, &peer_norm);
    const bool match = (has_norm && peer_ok && normalized == peer_norm) ||
                       (peer.device_address == peer_device_address);
    if (match && peer.has_wfd && peer.wfd_info.control_port != 0) {
      return peer.wfd_info.control_port;
    }
  }
  return kDefaultWfdRtspPort;
}

void MiracastSink::TransitionStateOnThread(MiracastSinkState new_state) {
  if (state_ == new_state) {
    return;
  }
  AVE_LOG(LS_INFO) << "MiracastSink: state "
                   << MiracastSinkStateToString(state_) << " -> "
                   << MiracastSinkStateToString(new_state);
  state_ = new_state;
  {
    std::scoped_lock lock(snapshot_mutex_);
    state_snapshot_ = state_;
  }
  if (observer_) {
    observer_->OnStateChanged(state_);
  }
}

void MiracastSink::NotifyErrorOnThread(status_t error,
                                       const std::string& detail) {
  TransitionStateOnThread(MiracastSinkState::kError);
  if (observer_) {
    observer_->OnError(error, detail);
  }
}

}  // namespace miracast
}  // namespace cast
}  // namespace ave
