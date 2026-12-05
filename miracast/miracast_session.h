/*
 * miracast_session.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_MIRACAST_MIRACAST_SESSION_H_
#define AV_CAST_MIRACAST_MIRACAST_SESSION_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "av_cast/miracast/rtsp_message.h"
#include "av_cast/miracast/wfd/wfd_capabilities.h"
#include "av_cast/miracast/wfd/wfd_parameters.h"
#include "av_cast/miracast/wfd/wfd_types.h"
#include "base/errors.h"

namespace ave {
namespace base {
class TaskRunner;
class TaskRunnerFactory;
namespace net {
class SocketThread;
}  // namespace net
}  // namespace base

namespace cast {
namespace miracast {

enum class MiracastSessionState {
  kIdle = 0,
  kConnecting,
  kConnected,
  kNegotiating,
  kSetup,
  kPlaying,
  kPaused,
  kTeardown,
  kStopped,
  kError,
};

const char* MiracastSessionStateToString(MiracastSessionState state);

// Abstract bidirectional byte-stream transport for RTSP control traffic.
// Production code uses TCP via base::net::AsyncTCPSocket; tests may inject an
// in-memory transport for deterministic state-machine verification.
class RtspTransport {
 public:
  class Listener {
   public:
    virtual ~Listener() = default;
    virtual void OnConnected() = 0;
    virtual void OnDataReceived(const uint8_t* data, size_t size) = 0;
    virtual void OnClosed(status_t error) = 0;
  };

  virtual ~RtspTransport() = default;
  virtual status_t Connect(const std::string& host, uint16_t port) = 0;
  virtual status_t Send(const uint8_t* data, size_t size) = 0;
  virtual void Close() = 0;
  virtual void SetListener(Listener* listener) = 0;
};

using RtspTransportFactory = std::function<std::unique_ptr<RtspTransport>(
    base::net::SocketThread* io_thread,
    base::TaskRunner* callback_runner)>;

struct MiracastSessionConfig {
  WfdCapabilities capabilities = WfdCapabilities::CreateDefaultSink();

  // TCP connect retry settings (Sources often take 100-500 ms after P2P IP
  // ready before listening on the WFD RTSP control port).
  int connect_retry_interval_ms = 300;
  int connect_max_retries = 10;

  // Per-transaction RTSP response timeout.
  int transaction_timeout_ms = 10000;

  // M16 keep-alive watchdog timeout. When <= 0, derived automatically from
  // M6 Session header timeout (+5s grace, default 65s).
  int keepalive_timeout_ms = 0;

  // Watchdog polling interval on the event loop.
  int watchdog_interval_ms = 1000;

  // Minimum interval between M13 wfd_idr_request transmissions.
  int min_idr_interval_ms = 500;

  // Maximum time to wait for M8 TEARDOWN 200 OK before closing TCP.
  int teardown_timeout_ms = 2000;

  // Optional shared network Reactor thread used strictly for non-blocking TCP
  // socket I/O. When null (and transport_factory is unset), MiracastSession
  // creates and owns a SocketThread.
  base::net::SocketThread* io_thread = nullptr;

  // Optional external TaskRunner for RTSP state machine, timers, and Listener
  // callbacks. When null, MiracastSession creates a private TaskRunner via
  // task_runner_factory (or the default factory).
  base::TaskRunner* control_runner = nullptr;
  base::TaskRunnerFactory* task_runner_factory = nullptr;

  // Optional custom transport factory (defaults to TCP AsyncTCPSocket).
  RtspTransportFactory transport_factory;
};

// Implements the Wi-Fi Display (Miracast) Sink RTSP control session:
//   - RTSP TCP connection (with connect retry/backoff)
//   - WFD M1/M2 OPTIONS capability exchange
//   - WFD M3 GET_PARAMETER Sink capability reporting
//   - WFD M4 SET_PARAMETER negotiated video/audio/URL parameter ingestion
//   - WFD M5 SET_PARAMETER trigger dispatch (SETUP / PLAY / PAUSE / TEARDOWN)
//   - WFD M6 SETUP RTP transport & Session negotiation
//   - WFD M7 PLAY / M9 PAUSE / M8 TEARDOWN
//   - WFD M13 IDR keyframe request (rate-limited)
//   - WFD M16 Keep-Alive handling & watchdog timeout
//   - Bidirectional CSeq transaction tracking
class MiracastSession : public RtspTransport::Listener {
 public:
  class Listener {
   public:
    virtual ~Listener() = default;

    virtual void OnSessionStateChanged(MiracastSessionState state) = 0;
    virtual void OnParametersNegotiated(const WfdSessionParameters& params) {}
    virtual void OnTransportNegotiated(const WfdTransportInfo& transport) {}
    virtual void OnStandbyRequested() {}
    virtual void OnSessionError(status_t error, const std::string& detail) = 0;
    virtual void OnSessionClosed() = 0;
  };

  explicit MiracastSession(MiracastSessionConfig config = {});
  ~MiracastSession() override;

  MiracastSession(const MiracastSession&) = delete;
  MiracastSession& operator=(const MiracastSession&) = delete;

  // Registers or clears the listener. Passing nullptr synchronously detaches
  // the listener on the session event thread so no callbacks fire afterward.
  void SetListener(Listener* listener);

  // Updates local RTP/RTCP ports before M3 negotiation (e.g., once the UDP
  // pipeline binds an ephemeral or configured local port).
  void SetLocalRtpPorts(uint16_t rtp_port0, uint16_t rtp_port1 = 0);

  // Connects to the Miracast Source's RTSP server (`peer_ip:rtsp_port`) and
  // starts WFD M1-M7 negotiation.
  status_t Start(const std::string& peer_ip,
                 uint16_t rtsp_port = kDefaultWfdRtspPort);

  // Gracefully tears down the session (sending M8 TEARDOWN if established).
  status_t Teardown();

  // Synchronously stops the session and closes the transport. Guaranteed no
  // listener callbacks execute after Stop() returns.
  void Stop();

  // Sends M13 SET_PARAMETER wfd_idr_request to request an H.264 IDR frame.
  status_t RequestIdr();

  // Sends M9 PAUSE or M7 PLAY when a session is established.
  status_t Pause();
  status_t Resume();

  MiracastSessionState GetState() const;
  std::string GetSessionId() const;
  WfdSessionParameters GetNegotiatedParameters() const;
  WfdTransportInfo GetTransportInfo() const;

 private:
  enum class OutgoingStep {
    kM2Options = 0,
    kM6Setup,
    kM7Play,
    kM8Teardown,
    kM9Pause,
    kM13IdrRequest,
  };

  struct PendingTransaction {
    int cseq = 0;
    std::string method;
    OutgoingStep step = OutgoingStep::kM2Options;
    int64_t sent_time_ms = 0;
  };

  // RtspTransport::Listener (called on control_runner_).
  void OnConnected() override;
  void OnDataReceived(const uint8_t* data, size_t size) override;
  void OnClosed(status_t error) override;

  // Internal event-thread operations.
  void StartOnThread(uint64_t generation,
                     const std::string& peer_ip,
                     uint16_t rtsp_port);
  void InitiateConnectOnThread(uint64_t generation);
  void StopOnThread(bool notify_closed);
  void TeardownOnThread();
  void RequestIdrOnThread();
  void PauseOnThread();
  void ResumeOnThread();

  void HandleMessageOnThread(const RtspMessage& msg);
  void HandleRequestOnThread(const RtspMessage& req);
  void HandleResponseOnThread(const RtspMessage& resp);

  void HandleM1OptionsOnThread(const RtspMessage& req, int cseq);
  void HandleGetParameterOnThread(const RtspMessage& req, int cseq);
  void HandleSetParameterOnThread(const RtspMessage& req, int cseq);

  void SendM2OptionsOnThread();
  void SendM6SetupOnThread();
  void SendM7PlayOnThread();
  void SendM8TeardownOnThread();
  void SendM9PauseOnThread();
  void SendM13IdrRequestOnThread();

  status_t SendRequestOnThread(RtspMessage req, OutgoingStep step);
  status_t SendMessageOnThread(const RtspMessage& msg);
  void SendSimpleResponseOnThread(int status_code,
                                  const std::string& reason,
                                  int cseq);

  void ScheduleWatchdogOnThread(uint64_t generation);
  void OnWatchdogTickOnThread(uint64_t generation);
  void FailSessionOnThread(status_t error, const std::string& detail);
  void TransitionStateOnThread(MiracastSessionState new_state);
  std::string EffectivePresentationUrlOnThread() const;
  int EffectiveKeepaliveTimeoutMsOnThread() const;
  static int64_t NowMs();

  void RunOnControlRunnerSync(std::function<void()> task);

  MiracastSessionConfig config_;
  std::unique_ptr<base::net::SocketThread> owned_io_thread_;
  base::net::SocketThread* io_thread_ = nullptr;
  std::unique_ptr<base::TaskRunnerFactory> owned_task_runner_factory_;
  std::unique_ptr<base::TaskRunner> owned_control_runner_;
  base::TaskRunner* control_runner_ = nullptr;
  std::shared_ptr<std::atomic<bool>> alive_;

  // Shared read-only snapshots protected by snapshot_mutex_.
  mutable std::mutex snapshot_mutex_;
  std::atomic<bool> started_or_listening_{false};
  MiracastSessionState state_snapshot_ = MiracastSessionState::kIdle;
  std::string session_id_snapshot_;
  WfdSessionParameters negotiated_params_snapshot_;
  WfdTransportInfo transport_info_snapshot_;

  // Event-thread-only state below.
  Listener* listener_ = nullptr;
  uint64_t generation_ = 0;
  MiracastSessionState state_ = MiracastSessionState::kIdle;

  std::string peer_ip_;
  uint16_t rtsp_port_ = kDefaultWfdRtspPort;
  int connect_attempts_ = 0;

  std::unique_ptr<RtspTransport> transport_;
  RtspMessageFramer framer_;

  int next_cseq_ = 1;
  std::map<int, PendingTransaction> pending_transactions_;

  std::string session_id_;
  int session_timeout_sec_ = 60;
  WfdSessionParameters negotiated_params_;
  WfdTransportInfo transport_info_;

  bool m1_received_ = false;
  bool m2_completed_ = false;
  bool watchdog_running_ = false;
  int64_t last_keepalive_ms_ = 0;
  int64_t last_idr_request_ms_ = 0;
};

}  // namespace miracast
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_MIRACAST_MIRACAST_SESSION_H_
