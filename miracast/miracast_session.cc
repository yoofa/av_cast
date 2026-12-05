/*
 * miracast_session.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/miracast/miracast_session.h"

#include <algorithm>
#include <chrono>
#include <utility>
#include <vector>

#include "base/logging.h"
#include "base/net/async_tcp_socket.h"
#include "base/net/socket.h"
#include "base/net/socket_address.h"
#include "base/net/socket_thread.h"
#include "base/task_util/default_task_runner_factory.h"
#include "base/task_util/task_runner.h"
#include "base/third_party/sigslot/sigslot.h"

namespace ave {
namespace cast {
namespace miracast {

namespace {

constexpr const char* kSinkPublicMethods =
    "org.wfa.wfd1.0, GET_PARAMETER, SET_PARAMETER";

// Default TCP RtspTransport backed by base::net::AsyncTCPSocket on io_thread,
// dispatching all Listener callbacks onto callback_runner (TaskRunner).
class TcpRtspTransport final : public RtspTransport,
                               public sigslot::has_slots<> {
 public:
  TcpRtspTransport(base::net::SocketThread* io_thread,
                   base::TaskRunner* callback_runner)
      : io_thread_(io_thread),
        callback_runner_(callback_runner),
        alive_(std::make_shared<std::atomic<bool>>(true)) {}

  ~TcpRtspTransport() override {
    alive_->store(false);
    Close();
  }

  void SetListener(Listener* listener) override { listener_ = listener; }

  status_t Connect(const std::string& host, uint16_t port) override {
    Close();
    if (!io_thread_ || !io_thread_->socket_server() || !callback_runner_) {
      return NO_INIT;
    }

    const uint64_t token = active_token_.fetch_add(1) + 1;
    status_t err = OK;
    bool already_connected = false;
    RunOnIoThreadSync([this, &host, port, &err, &already_connected]() {
      base::net::Socket* raw_socket =
          io_thread_->socket_server()->CreateSocket(AF_INET, SOCK_STREAM);
      if (!raw_socket) {
        AVE_LOG(LS_ERROR) << "MiracastSession: failed to create TCP socket";
        err = UNKNOWN_ERROR;
        return;
      }
      raw_socket->SetOption(base::net::Socket::OPT_NODELAY, 1);

      base::net::SocketAddress remote(host, port);
      tcp_socket_.reset(base::net::AsyncTCPSocket::Create(
          raw_socket, base::net::SocketAddress(), remote));
      if (!tcp_socket_) {
        AVE_LOG(LS_WARNING)
            << "MiracastSession: TCP connect initiation failed: " << host << ":"
            << port;
        err = FAILED_TRANSACTION;
        return;
      }

      tcp_socket_->SignalConnect.connect(this, &TcpRtspTransport::OnTcpConnect);
      tcp_socket_->SignalReadPacket.connect(this, &TcpRtspTransport::OnTcpRead);
      tcp_socket_->SignalClose.connect(this, &TcpRtspTransport::OnTcpClose);

      already_connected = (tcp_socket_->GetState() ==
                           base::net::AsyncPacketSocket::STATE_CONNECTED);
      err = OK;
    });

    if (err == OK && already_connected) {
      auto alive = alive_;
      callback_runner_->PostTask([this, alive, token]() {
        if (!alive->load() || token != active_token_.load()) {
          return;
        }
        if (listener_) {
          listener_->OnConnected();
        }
      });
    }
    return err;
  }

  status_t Send(const uint8_t* data, size_t size) override {
    if (!io_thread_) {
      return NO_INIT;
    }
    status_t err = OK;
    RunOnIoThreadSync([this, data, size, &err]() {
      if (!tcp_socket_) {
        err = DEAD_OBJECT;
        return;
      }
      const int32_t sent = tcp_socket_->Send(data, size);
      err = (sent < 0) ? FAILED_TRANSACTION : OK;
    });
    return err;
  }

  void Close() override {
    active_token_.fetch_add(1);
    if (!io_thread_) {
      return;
    }
    RunOnIoThreadSync([this]() {
      if (tcp_socket_) {
        tcp_socket_->SignalConnect.disconnect(this);
        tcp_socket_->SignalReadPacket.disconnect(this);
        tcp_socket_->SignalClose.disconnect(this);
        tcp_socket_->Close();
        tcp_socket_.reset();
      }
    });
  }

 private:
  void RunOnIoThreadSync(std::function<void()> task) {
    if (!io_thread_) {
      return;
    }
    if (io_thread_->IsCurrent()) {
      task();
    } else {
      io_thread_->Invoke(std::move(task));
    }
  }

  void OnTcpConnect(base::net::AsyncPacketSocket* /*socket*/) {
    if (!callback_runner_ || !alive_->load()) {
      return;
    }
    auto alive = alive_;
    const uint64_t token = active_token_.load();
    callback_runner_->PostTask([this, alive, token]() {
      if (!alive->load() || token != active_token_.load()) {
        return;
      }
      if (listener_) {
        listener_->OnConnected();
      }
    });
  }

  void OnTcpRead(base::net::AsyncPacketSocket* /*socket*/,
                 const uint8_t* data,
                 size_t size,
                 const base::net::SocketAddress& /*remote_addr*/,
                 int64_t /*timestamp_us*/) {
    if (!callback_runner_ || !alive_->load() || !data || size == 0) {
      return;
    }
    auto alive = alive_;
    const uint64_t token = active_token_.load();
    std::vector<uint8_t> bytes(data, data + size);
    callback_runner_->PostTask(
        [this, alive, token, payload = std::move(bytes)]() {
          if (!alive->load() || token != active_token_.load()) {
            return;
          }
          if (listener_) {
            listener_->OnDataReceived(payload.data(), payload.size());
          }
        });
  }

  void OnTcpClose(base::net::AsyncPacketSocket* /*socket*/, int32_t error) {
    if (!callback_runner_ || !alive_->load()) {
      return;
    }
    auto alive = alive_;
    const uint64_t token = active_token_.load();
    const status_t status = (error == 0) ? OK : FAILED_TRANSACTION;
    callback_runner_->PostTask([this, alive, token, status]() {
      if (!alive->load() || token != active_token_.load()) {
        return;
      }
      if (listener_) {
        listener_->OnClosed(status);
      }
    });
  }

  base::net::SocketThread* io_thread_ = nullptr;
  base::TaskRunner* callback_runner_ = nullptr;
  std::unique_ptr<base::net::AsyncTCPSocket> tcp_socket_;
  Listener* listener_ = nullptr;
  std::atomic<uint64_t> active_token_{0};
  std::shared_ptr<std::atomic<bool>> alive_;
};

}  // namespace

const char* MiracastSessionStateToString(MiracastSessionState state) {
  switch (state) {
    case MiracastSessionState::kIdle:
      return "IDLE";
    case MiracastSessionState::kConnecting:
      return "CONNECTING";
    case MiracastSessionState::kConnected:
      return "CONNECTED";
    case MiracastSessionState::kNegotiating:
      return "NEGOTIATING";
    case MiracastSessionState::kSetup:
      return "SETUP";
    case MiracastSessionState::kPlaying:
      return "PLAYING";
    case MiracastSessionState::kPaused:
      return "PAUSED";
    case MiracastSessionState::kTeardown:
      return "TEARDOWN";
    case MiracastSessionState::kStopped:
      return "STOPPED";
    case MiracastSessionState::kError:
      return "ERROR";
  }
  return "UNKNOWN";
}

MiracastSession::MiracastSession(MiracastSessionConfig config)
    : config_(std::move(config)),
      alive_(std::make_shared<std::atomic<bool>>(true)) {
  if (config_.io_thread) {
    io_thread_ = config_.io_thread;
  } else if (!config_.transport_factory) {
    owned_io_thread_ = std::make_unique<base::net::SocketThread>();
    owned_io_thread_->Start();
    io_thread_ = owned_io_thread_.get();
  }

  if (config_.control_runner) {
    control_runner_ = config_.control_runner;
  } else {
    base::TaskRunnerFactory* factory = config_.task_runner_factory;
    if (!factory) {
      owned_task_runner_factory_ = base::CreateDefaultTaskRunnerFactory();
      factory = owned_task_runner_factory_.get();
    }
    owned_control_runner_ =
        std::make_unique<base::TaskRunner>(factory->CreateTaskRunner(
            "miracast_session", base::TaskRunnerFactory::Priority::NORMAL));
    control_runner_ = owned_control_runner_.get();
  }
}

MiracastSession::~MiracastSession() {
  Stop();
  alive_->store(false);
  RunOnControlRunnerSync([]() {});
  owned_control_runner_.reset();
  control_runner_ = nullptr;
  if (owned_io_thread_) {
    owned_io_thread_->Stop();
    owned_io_thread_.reset();
  }
  io_thread_ = nullptr;
}

void MiracastSession::RunOnControlRunnerSync(std::function<void()> task) {
  if (!control_runner_) {
    return;
  }
  if (control_runner_->IsCurrent()) {
    task();
  } else {
    control_runner_->PostTaskAndWait(std::move(task));
  }
}

void MiracastSession::SetListener(Listener* listener) {
  if (listener != nullptr) {
    started_or_listening_.store(true);
  }
  RunOnControlRunnerSync([this, listener]() { listener_ = listener; });
}

void MiracastSession::SetLocalRtpPorts(uint16_t rtp_port0, uint16_t rtp_port1) {
  RunOnControlRunnerSync([this, rtp_port0, rtp_port1]() {
    config_.capabilities.rtp_port0 = rtp_port0;
    config_.capabilities.rtp_port1 = rtp_port1;
  });
}

status_t MiracastSession::Start(const std::string& peer_ip,
                                uint16_t rtsp_port) {
  if (peer_ip.empty() || rtsp_port == 0) {
    return BAD_VALUE;
  }
  if (!control_runner_) {
    return NO_INIT;
  }
  started_or_listening_.store(true);
  auto alive = alive_;
  control_runner_->PostTask([this, alive, peer_ip, rtsp_port]() {
    if (!alive->load()) {
      return;
    }
    const uint64_t gen = ++generation_;
    StartOnThread(gen, peer_ip, rtsp_port);
  });
  return OK;
}

status_t MiracastSession::Teardown() {
  if (!control_runner_) {
    return NO_INIT;
  }
  if (control_runner_->IsCurrent()) {
    TeardownOnThread();
  } else {
    auto alive = alive_;
    control_runner_->PostTask([this, alive]() {
      if (!alive->load()) {
        return;
      }
      TeardownOnThread();
    });
  }
  return OK;
}

void MiracastSession::Stop() {
  if (!control_runner_ || !started_or_listening_.exchange(false)) {
    return;
  }
  RunOnControlRunnerSync([this]() {
    ++generation_;
    listener_ = nullptr;
    StopOnThread(/*notify_closed=*/false);
  });
}

status_t MiracastSession::RequestIdr() {
  if (!control_runner_) {
    return NO_INIT;
  }
  auto alive = alive_;
  control_runner_->PostTask([this, alive]() {
    if (!alive->load()) {
      return;
    }
    RequestIdrOnThread();
  });
  return OK;
}

status_t MiracastSession::Pause() {
  if (!control_runner_) {
    return NO_INIT;
  }
  auto alive = alive_;
  control_runner_->PostTask([this, alive]() {
    if (!alive->load()) {
      return;
    }
    PauseOnThread();
  });
  return OK;
}

status_t MiracastSession::Resume() {
  if (!control_runner_) {
    return NO_INIT;
  }
  auto alive = alive_;
  control_runner_->PostTask([this, alive]() {
    if (!alive->load()) {
      return;
    }
    ResumeOnThread();
  });
  return OK;
}

MiracastSessionState MiracastSession::GetState() const {
  std::scoped_lock lock(snapshot_mutex_);
  return state_snapshot_;
}

std::string MiracastSession::GetSessionId() const {
  std::scoped_lock lock(snapshot_mutex_);
  return session_id_snapshot_;
}

WfdSessionParameters MiracastSession::GetNegotiatedParameters() const {
  std::scoped_lock lock(snapshot_mutex_);
  return negotiated_params_snapshot_;
}

WfdTransportInfo MiracastSession::GetTransportInfo() const {
  std::scoped_lock lock(snapshot_mutex_);
  return transport_info_snapshot_;
}

void MiracastSession::StartOnThread(uint64_t generation,
                                    const std::string& peer_ip,
                                    uint16_t rtsp_port) {
  if (generation != generation_) {
    return;
  }

  // Clean up any previous run without notifying closed.
  StopOnThread(/*notify_closed=*/false);

  peer_ip_ = peer_ip;
  rtsp_port_ = rtsp_port;
  connect_attempts_ = 0;
  next_cseq_ = 1;
  pending_transactions_.clear();
  framer_.Reset();
  session_id_.clear();
  session_timeout_sec_ = 60;
  negotiated_params_ = {};
  transport_info_ = {};
  m1_received_ = false;
  m2_completed_ = false;
  last_keepalive_ms_ = 0;
  last_idr_request_ms_ = 0;

  {
    std::scoped_lock lock(snapshot_mutex_);
    session_id_snapshot_.clear();
    negotiated_params_snapshot_ = {};
    transport_info_snapshot_ = {};
  }

  TransitionStateOnThread(MiracastSessionState::kConnecting);
  InitiateConnectOnThread(generation);
}

void MiracastSession::InitiateConnectOnThread(uint64_t generation) {
  if (generation != generation_ ||
      state_ != MiracastSessionState::kConnecting) {
    return;
  }

  ++connect_attempts_;
  AVE_LOG(LS_INFO) << "MiracastSession: connecting to " << peer_ip_ << ":"
                   << rtsp_port_ << " (attempt " << connect_attempts_ << "/"
                   << (config_.connect_max_retries + 1) << ")";

  if (config_.transport_factory) {
    transport_ = config_.transport_factory(io_thread_, control_runner_);
  } else {
    transport_ =
        std::make_unique<TcpRtspTransport>(io_thread_, control_runner_);
  }
  if (!transport_) {
    FailSessionOnThread(NO_MEMORY, "Failed to create RTSP transport");
    return;
  }
  transport_->SetListener(this);

  status_t err = transport_->Connect(peer_ip_, rtsp_port_);
  if (err != OK) {
    transport_->SetListener(nullptr);
    transport_->Close();
    transport_.reset();

    if (connect_attempts_ <= config_.connect_max_retries) {
      auto alive = alive_;
      control_runner_->PostDelayedTask(
          [this, alive, generation]() {
            if (!alive->load()) {
              return;
            }
            InitiateConnectOnThread(generation);
          },
          static_cast<uint64_t>(
              std::max(0, config_.connect_retry_interval_ms)) *
              1000ULL);
    } else {
      FailSessionOnThread(err, "RTSP TCP connect failed after retries");
    }
  }
}

void MiracastSession::StopOnThread(bool notify_closed) {
  watchdog_running_ = false;
  pending_transactions_.clear();
  framer_.Reset();

  if (transport_) {
    transport_->SetListener(nullptr);
    transport_->Close();
    transport_.reset();
  }

  const bool was_active = state_ != MiracastSessionState::kIdle &&
                          state_ != MiracastSessionState::kStopped;
  if (was_active) {
    TransitionStateOnThread(MiracastSessionState::kStopped);
  }
  if (notify_closed && listener_) {
    listener_->OnSessionClosed();
  }
}

void MiracastSession::TeardownOnThread() {
  if (state_ == MiracastSessionState::kIdle ||
      state_ == MiracastSessionState::kStopped ||
      state_ == MiracastSessionState::kTeardown) {
    return;
  }

  if (transport_ && !session_id_.empty() &&
      (state_ == MiracastSessionState::kSetup ||
       state_ == MiracastSessionState::kPlaying ||
       state_ == MiracastSessionState::kPaused)) {
    SendM8TeardownOnThread();
    const uint64_t gen = generation_;
    auto alive = alive_;
    control_runner_->PostDelayedTask(
        [this, alive, gen]() {
          if (!alive->load()) {
            return;
          }
          if (gen == generation_ && state_ == MiracastSessionState::kTeardown) {
            AVE_LOG(LS_WARNING)
                << "MiracastSession: TEARDOWN response timed out, closing";
            StopOnThread(/*notify_closed=*/true);
          }
        },
        static_cast<uint64_t>(std::max(0, config_.teardown_timeout_ms)) *
            1000ULL);
  } else {
    StopOnThread(/*notify_closed=*/true);
  }
}

void MiracastSession::RequestIdrOnThread() {
  if (state_ != MiracastSessionState::kPlaying || session_id_.empty() ||
      !transport_) {
    return;
  }
  const int64_t now = NowMs();
  if (last_idr_request_ms_ != 0 &&
      (now - last_idr_request_ms_) < config_.min_idr_interval_ms) {
    return;
  }
  last_idr_request_ms_ = now;
  SendM13IdrRequestOnThread();
}

void MiracastSession::PauseOnThread() {
  if (state_ != MiracastSessionState::kPlaying || session_id_.empty() ||
      !transport_) {
    return;
  }
  SendM9PauseOnThread();
}

void MiracastSession::ResumeOnThread() {
  if (state_ != MiracastSessionState::kPaused || session_id_.empty() ||
      !transport_) {
    return;
  }
  SendM7PlayOnThread();
}

void MiracastSession::OnConnected() {
  if (state_ != MiracastSessionState::kConnecting) {
    return;
  }
  AVE_LOG(LS_INFO) << "MiracastSession: RTSP TCP connected to " << peer_ip_
                   << ":" << rtsp_port_;
  TransitionStateOnThread(MiracastSessionState::kConnected);
  last_keepalive_ms_ = NowMs();
  ScheduleWatchdogOnThread(generation_);
}

void MiracastSession::OnDataReceived(const uint8_t* data, size_t size) {
  if (!transport_ || state_ == MiracastSessionState::kStopped ||
      state_ == MiracastSessionState::kIdle) {
    return;
  }

  std::vector<RtspMessage> messages;
  status_t err = framer_.Feed(data, size, &messages);
  if (err != OK) {
    FailSessionOnThread(BAD_VALUE, "Malformed RTSP message framing");
    return;
  }

  for (const auto& msg : messages) {
    HandleMessageOnThread(msg);
    if (state_ == MiracastSessionState::kStopped ||
        state_ == MiracastSessionState::kError) {
      break;
    }
  }
}

void MiracastSession::OnClosed(status_t error) {
  if (state_ == MiracastSessionState::kStopped ||
      state_ == MiracastSessionState::kIdle) {
    return;
  }

  // During kConnecting, a TCP connection refusal/reset is retryable.
  if (state_ == MiracastSessionState::kConnecting) {
    if (transport_) {
      transport_->SetListener(nullptr);
      transport_->Close();
      transport_.reset();
    }
    if (connect_attempts_ <= config_.connect_max_retries) {
      const uint64_t gen = generation_;
      auto alive = alive_;
      AVE_LOG(LS_INFO) << "MiracastSession: connect attempt failed, retrying "
                          "in "
                       << config_.connect_retry_interval_ms << " ms";
      control_runner_->PostDelayedTask(
          [this, alive, gen]() {
            if (!alive->load()) {
              return;
            }
            InitiateConnectOnThread(gen);
          },
          static_cast<uint64_t>(
              std::max(0, config_.connect_retry_interval_ms)) *
              1000ULL);
      return;
    }
    FailSessionOnThread(error != OK ? error : FAILED_TRANSACTION,
                        "RTSP TCP connection refused after retries");
    return;
  }

  if (state_ == MiracastSessionState::kTeardown) {
    StopOnThread(/*notify_closed=*/true);
    return;
  }

  if (error == OK) {
    AVE_LOG(LS_INFO) << "MiracastSession: RTSP connection closed by peer";
    StopOnThread(/*notify_closed=*/true);
  } else {
    FailSessionOnThread(error, "RTSP TCP connection lost");
  }
}

void MiracastSession::HandleMessageOnThread(const RtspMessage& msg) {
  if (msg.IsRequest()) {
    HandleRequestOnThread(msg);
  } else {
    HandleResponseOnThread(msg);
  }
}

void MiracastSession::HandleRequestOnThread(const RtspMessage& req) {
  auto cseq_opt = req.GetCSeq();
  const int cseq = cseq_opt.value_or(0);

  // Any valid incoming request from the Source proves liveness.
  last_keepalive_ms_ = NowMs();

  AVE_LOG(LS_INFO) << "MiracastSession: <-- " << req.method << " " << req.uri
                   << " (CSeq=" << cseq << ", body=" << req.body.size() << "B)";

  if (req.method == "OPTIONS") {
    HandleM1OptionsOnThread(req, cseq);
  } else if (req.method == "GET_PARAMETER") {
    HandleGetParameterOnThread(req, cseq);
  } else if (req.method == "SET_PARAMETER") {
    HandleSetParameterOnThread(req, cseq);
  } else {
    AVE_LOG(LS_WARNING) << "MiracastSession: unsupported incoming RTSP method: "
                        << req.method;
    SendSimpleResponseOnThread(501, "Not Implemented", cseq);
  }
}

void MiracastSession::HandleM1OptionsOnThread(const RtspMessage& /*req*/,
                                              int cseq) {
  RtspMessage resp = RtspMessage::MakeResponse(200, "OK", cseq);
  resp.SetHeader("Public", kSinkPublicMethods);
  if (SendMessageOnThread(resp) != OK) {
    FailSessionOnThread(FAILED_TRANSACTION, "Failed to send M1 response");
    return;
  }

  if (!m1_received_) {
    m1_received_ = true;
    TransitionStateOnThread(MiracastSessionState::kNegotiating);
    // WFD spec: Sink immediately initiates M2 OPTIONS after answering M1.
    SendM2OptionsOnThread();
  }
}

void MiracastSession::HandleGetParameterOnThread(const RtspMessage& req,
                                                 int cseq) {
  const auto names = ParseWfdParameterNames(req.body);
  if (names.empty()) {
    // WFD M16 Keep-Alive: empty GET_PARAMETER request.
    AVE_LOG(LS_VERBOSE) << "MiracastSession: M16 Keep-Alive received";
    SendSimpleResponseOnThread(200, "OK", cseq);
    return;
  }

  // WFD M3 Capability Query.
  AVE_LOG(LS_INFO) << "MiracastSession: M3 query:\n" << req.body;
  std::vector<std::pair<std::string, std::string>> entries;
  entries.reserve(names.size());
  for (const auto& name : names) {
    auto val = config_.capabilities.FormatParameterValue(name);
    if (val) {
      entries.emplace_back(name, *val);
    } else {
      AVE_LOG(LS_INFO) << "MiracastSession: ignoring unsupported M3 key: "
                       << name;
    }
  }

  RtspMessage resp = RtspMessage::MakeResponse(200, "OK", cseq);
  resp.body = SerializeWfdParameters(entries, /*bare_when_empty=*/false);
  if (!resp.body.empty()) {
    resp.SetHeader("Content-Type", "text/parameters");
  }
  AVE_LOG(LS_INFO) << "MiracastSession: M3 reply:\n" << resp.body;
  if (SendMessageOnThread(resp) != OK) {
    FailSessionOnThread(FAILED_TRANSACTION, "Failed to send M3 response");
  }
}

void MiracastSession::HandleSetParameterOnThread(const RtspMessage& req,
                                                 int cseq) {
  AVE_LOG(LS_INFO) << "MiracastSession: SET_PARAMETER body:\n" << req.body;
  WfdSessionParameters updated = negotiated_params_;
  if (ParseWfdSetParameters(req.body, &updated) != OK) {
    SendSimpleResponseOnThread(400, "Bad Request", cseq);
    return;
  }

  const auto trigger = updated.trigger_method;
  const bool standby = updated.standby;
  const bool has_session_params = !updated.video_formats_raw.empty() ||
                                  !updated.audio_codecs_raw.empty() ||
                                  !updated.presentation_url_0.empty() ||
                                  updated.client_rtp_ports.has_value();

  negotiated_params_ = updated;
  {
    std::scoped_lock lock(snapshot_mutex_);
    negotiated_params_snapshot_ = negotiated_params_;
  }

  // Per WFD spec, always reply 200 OK to M4/M5 BEFORE issuing the triggered
  // M6/M7/M8/M9 request.
  if (SendMessageOnThread(RtspMessage::MakeResponse(200, "OK", cseq)) != OK) {
    FailSessionOnThread(FAILED_TRANSACTION,
                        "Failed to send SET_PARAMETER response");
    return;
  }

  if (has_session_params && listener_) {
    // Covers both standalone M4 and combined M4+M5 SET_PARAMETER requests.
    listener_->OnParametersNegotiated(negotiated_params_);
  }

  if (standby) {
    TransitionStateOnThread(MiracastSessionState::kPaused);
    if (listener_) {
      listener_->OnStandbyRequested();
    }
  }

  if (trigger.has_value()) {
    AVE_LOG(LS_INFO) << "MiracastSession: M5 trigger_method="
                     << WfdTriggerMethodToString(*trigger);
    switch (*trigger) {
      case WfdTriggerMethod::kSetup:
        SendM6SetupOnThread();
        break;
      case WfdTriggerMethod::kPlay:
        SendM7PlayOnThread();
        break;
      case WfdTriggerMethod::kPause:
        SendM9PauseOnThread();
        break;
      case WfdTriggerMethod::kTeardown:
        TeardownOnThread();
        break;
    }
  }
}

void MiracastSession::HandleResponseOnThread(const RtspMessage& resp) {
  auto cseq_opt = resp.GetCSeq();
  if (!cseq_opt) {
    AVE_LOG(LS_WARNING) << "MiracastSession: response missing CSeq";
    return;
  }
  const int cseq = *cseq_opt;
  auto it = pending_transactions_.find(cseq);
  if (it == pending_transactions_.end()) {
    AVE_LOG(LS_WARNING) << "MiracastSession: unexpected response for CSeq="
                        << cseq;
    return;
  }

  const PendingTransaction txn = it->second;
  pending_transactions_.erase(it);
  last_keepalive_ms_ = NowMs();

  AVE_LOG(LS_INFO) << "MiracastSession: <-- " << resp.status_code << " "
                   << resp.reason_phrase << " (CSeq=" << cseq << ", for "
                   << txn.method << ")";

  if (resp.status_code != 200) {
    // Non-fatal for M13 IDR request; fatal for M2/M6/M7.
    if (txn.step == OutgoingStep::kM13IdrRequest) {
      AVE_LOG(LS_WARNING) << "MiracastSession: M13 IDR request rejected ("
                          << resp.status_code << ")";
      return;
    }
    if (txn.step == OutgoingStep::kM8Teardown) {
      StopOnThread(/*notify_closed=*/true);
      return;
    }
    FailSessionOnThread(FAILED_TRANSACTION,
                        txn.method + " failed with RTSP " +
                            std::to_string(resp.status_code) + " " +
                            resp.reason_phrase);
    return;
  }

  switch (txn.step) {
    case OutgoingStep::kM2Options: {
      m2_completed_ = true;
      auto pub = resp.GetHeader("Public");
      if (!pub || pub->find(kWfdOptionTag) == std::string::npos) {
        AVE_LOG(LS_WARNING)
            << "MiracastSession: M2 response Public header missing "
            << kWfdOptionTag << ": " << pub.value_or("<none>");
      }
      break;
    }

    case OutgoingStep::kM6Setup: {
      auto session_hdr = resp.GetHeader("Session");
      if (!session_hdr) {
        FailSessionOnThread(BAD_VALUE, "M6 SETUP response missing Session");
        return;
      }
      WfdSessionHeader parsed_session;
      if (!ParseRtspSessionHeader(*session_hdr, &parsed_session)) {
        FailSessionOnThread(BAD_VALUE, "M6 SETUP malformed Session header");
        return;
      }
      session_id_ = parsed_session.session_id;
      session_timeout_sec_ = parsed_session.timeout_seconds;

      WfdTransportInfo transport_info;
      transport_info.client_rtp_port = config_.capabilities.rtp_port0;
      transport_info.client_rtcp_port = config_.capabilities.rtp_port1;
      if (auto transport_hdr = resp.GetHeader("Transport")) {
        WfdTransportInfo parsed_transport;
        if (ParseRtspTransportHeader(*transport_hdr, &parsed_transport)) {
          if (parsed_transport.client_rtp_port == 0) {
            parsed_transport.client_rtp_port = config_.capabilities.rtp_port0;
          }
          if (parsed_transport.client_rtcp_port == 0) {
            parsed_transport.client_rtcp_port = config_.capabilities.rtp_port1;
          }
          transport_info = parsed_transport;
        }
      }
      transport_info_ = transport_info;

      {
        std::scoped_lock lock(snapshot_mutex_);
        session_id_snapshot_ = session_id_;
        transport_info_snapshot_ = transport_info_;
      }

      TransitionStateOnThread(MiracastSessionState::kSetup);
      if (listener_) {
        listener_->OnTransportNegotiated(transport_info_);
      }

      // Per WFD spec, Sink sends M7 PLAY immediately after M6 SETUP succeeds.
      SendM7PlayOnThread();
      break;
    }

    case OutgoingStep::kM7Play:
      last_keepalive_ms_ = NowMs();
      TransitionStateOnThread(MiracastSessionState::kPlaying);
      break;

    case OutgoingStep::kM9Pause:
      TransitionStateOnThread(MiracastSessionState::kPaused);
      break;

    case OutgoingStep::kM8Teardown:
      StopOnThread(/*notify_closed=*/true);
      break;

    case OutgoingStep::kM13IdrRequest:
      AVE_LOG(LS_VERBOSE) << "MiracastSession: M13 IDR request acknowledged";
      break;
  }
}

void MiracastSession::SendM2OptionsOnThread() {
  RtspMessage req = RtspMessage::MakeRequest("OPTIONS", "*", next_cseq_);
  req.SetHeader("Require", kWfdOptionTag);
  SendRequestOnThread(std::move(req), OutgoingStep::kM2Options);
}

void MiracastSession::SendM6SetupOnThread() {
  const std::string uri = EffectivePresentationUrlOnThread();
  RtspMessage req = RtspMessage::MakeRequest("SETUP", uri, next_cseq_);

  std::string transport = "RTP/AVP/UDP;unicast;client_port=" +
                          std::to_string(config_.capabilities.rtp_port0);
  if (config_.capabilities.rtp_port1 > 0) {
    transport += "-" + std::to_string(config_.capabilities.rtp_port1);
  }
  req.SetHeader("Transport", transport);
  SendRequestOnThread(std::move(req), OutgoingStep::kM6Setup);
}

void MiracastSession::SendM7PlayOnThread() {
  const std::string uri = EffectivePresentationUrlOnThread();
  RtspMessage req = RtspMessage::MakeRequest("PLAY", uri, next_cseq_);
  if (!session_id_.empty()) {
    req.SetHeader("Session", session_id_);
  }
  SendRequestOnThread(std::move(req), OutgoingStep::kM7Play);
}

void MiracastSession::SendM8TeardownOnThread() {
  const std::string uri = EffectivePresentationUrlOnThread();
  RtspMessage req = RtspMessage::MakeRequest("TEARDOWN", uri, next_cseq_);
  if (!session_id_.empty()) {
    req.SetHeader("Session", session_id_);
  }
  TransitionStateOnThread(MiracastSessionState::kTeardown);
  SendRequestOnThread(std::move(req), OutgoingStep::kM8Teardown);
}

void MiracastSession::SendM9PauseOnThread() {
  const std::string uri = EffectivePresentationUrlOnThread();
  RtspMessage req = RtspMessage::MakeRequest("PAUSE", uri, next_cseq_);
  if (!session_id_.empty()) {
    req.SetHeader("Session", session_id_);
  }
  SendRequestOnThread(std::move(req), OutgoingStep::kM9Pause);
}

void MiracastSession::SendM13IdrRequestOnThread() {
  const std::string uri = EffectivePresentationUrlOnThread();
  RtspMessage req = RtspMessage::MakeRequest("SET_PARAMETER", uri, next_cseq_);
  if (!session_id_.empty()) {
    req.SetHeader("Session", session_id_);
  }
  req.SetHeader("Content-Type", "text/parameters");
  req.body = SerializeWfdParameters({{"wfd_idr_request", ""}});
  SendRequestOnThread(std::move(req), OutgoingStep::kM13IdrRequest);
}

status_t MiracastSession::SendRequestOnThread(RtspMessage req,
                                              OutgoingStep step) {
  const int cseq = next_cseq_++;
  req.SetHeader("CSeq", std::to_string(cseq));

  AVE_LOG(LS_INFO) << "MiracastSession: --> " << req.method << " " << req.uri
                   << " (CSeq=" << cseq << ")";

  status_t err = SendMessageOnThread(req);
  if (err != OK) {
    FailSessionOnThread(err, "Failed to send RTSP " + req.method);
    return err;
  }

  PendingTransaction txn;
  txn.cseq = cseq;
  txn.method = req.method;
  txn.step = step;
  txn.sent_time_ms = NowMs();
  pending_transactions_[cseq] = txn;
  return OK;
}

status_t MiracastSession::SendMessageOnThread(const RtspMessage& msg) {
  if (!transport_) {
    return DEAD_OBJECT;
  }
  const std::string wire = msg.Serialize();
  return transport_->Send(reinterpret_cast<const uint8_t*>(wire.data()),
                          wire.size());
}

void MiracastSession::SendSimpleResponseOnThread(int status_code,
                                                 const std::string& reason,
                                                 int cseq) {
  SendMessageOnThread(RtspMessage::MakeResponse(status_code, reason, cseq));
}

void MiracastSession::ScheduleWatchdogOnThread(uint64_t generation) {
  if (watchdog_running_ || generation != generation_) {
    return;
  }
  watchdog_running_ = true;
  const int interval_ms =
      config_.watchdog_interval_ms > 0 ? config_.watchdog_interval_ms : 1000;
  auto alive = alive_;
  control_runner_->PostDelayedTask(
      [this, alive, generation]() {
        if (!alive->load()) {
          return;
        }
        OnWatchdogTickOnThread(generation);
      },
      static_cast<uint64_t>(interval_ms) * 1000ULL);
}

void MiracastSession::OnWatchdogTickOnThread(uint64_t generation) {
  watchdog_running_ = false;
  if (generation != generation_ || state_ == MiracastSessionState::kIdle ||
      state_ == MiracastSessionState::kStopped ||
      state_ == MiracastSessionState::kError) {
    return;
  }

  const int64_t now = NowMs();

  // Check pending RTSP transaction timeouts.
  for (const auto& [cseq, txn] : pending_transactions_) {
    if ((now - txn.sent_time_ms) > config_.transaction_timeout_ms) {
      FailSessionOnThread(TIMED_OUT,
                          "RTSP transaction timeout for " + txn.method +
                              " (CSeq=" + std::to_string(cseq) + ")");
      return;
    }
  }

  // Check M16 Keep-Alive timeout while actively playing.
  const int keepalive_ms = EffectiveKeepaliveTimeoutMsOnThread();
  if (state_ == MiracastSessionState::kPlaying && keepalive_ms > 0 &&
      last_keepalive_ms_ > 0 && (now - last_keepalive_ms_) > keepalive_ms) {
    FailSessionOnThread(TIMED_OUT, "WFD M16 keep-alive timeout");
    return;
  }

  ScheduleWatchdogOnThread(generation);
}

void MiracastSession::FailSessionOnThread(status_t error,
                                          const std::string& detail) {
  AVE_LOG(LS_ERROR) << "MiracastSession: error=" << StatusToString(error)
                    << " detail=" << detail;
  watchdog_running_ = false;
  pending_transactions_.clear();
  framer_.Reset();
  if (transport_) {
    transport_->SetListener(nullptr);
    transport_->Close();
    transport_.reset();
  }
  TransitionStateOnThread(MiracastSessionState::kError);
  if (listener_) {
    listener_->OnSessionError(error, detail);
  }
}

void MiracastSession::TransitionStateOnThread(MiracastSessionState new_state) {
  if (state_ == new_state) {
    return;
  }
  AVE_LOG(LS_INFO) << "MiracastSession: state "
                   << MiracastSessionStateToString(state_) << " -> "
                   << MiracastSessionStateToString(new_state);
  state_ = new_state;
  {
    std::scoped_lock lock(snapshot_mutex_);
    state_snapshot_ = state_;
  }
  if (listener_) {
    listener_->OnSessionStateChanged(state_);
  }
}

std::string MiracastSession::EffectivePresentationUrlOnThread() const {
  if (!negotiated_params_.presentation_url_0.empty()) {
    return negotiated_params_.presentation_url_0;
  }
  return "rtsp://" + peer_ip_ + "/wfd1.0/streamid=0";
}

int MiracastSession::EffectiveKeepaliveTimeoutMsOnThread() const {
  if (config_.keepalive_timeout_ms > 0) {
    return config_.keepalive_timeout_ms;
  }
  // Default: Source's Session timeout + 5s network jitter grace.
  return (session_timeout_sec_ + 5) * 1000;
}

// static
int64_t MiracastSession::NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace miracast
}  // namespace cast
}  // namespace ave
