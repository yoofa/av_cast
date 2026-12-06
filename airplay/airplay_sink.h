/*
 * airplay_sink.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_AIRPLAY_AIRPLAY_SINK_H_
#define AV_CAST_AIRPLAY_AIRPLAY_SINK_H_

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "av_cast/airplay/airplay_capabilities.h"
#include "av_cast/airplay/airplay_config.h"
#include "av_cast/airplay/airplay_observer.h"
#include "av_cast/airplay/airplay_pipeline.h"
#include "av_cast/airplay/airplay_server.h"
#include "av_cast/airplay/airplay_session.h"
#include "av_cast/airplay/auth/airplay_crypto.h"
#include "base/errors.h"
#include "base/net/mdns/mdns_manager.h"
#include "base/net/socket_thread.h"
#include "base/task_util/task_runner.h"
#include "base/task_util/task_runner_factory.h"

namespace ave {
namespace cast {
namespace airplay {

// Top-level AirPlay Screen Mirroring & RAOP Audio Receiver.
//
// Threading model:
//  - ONE shared base::net::SocketThread (injected via AirPlayConfig::io_thread
//    or internally owned) handles all non-blocking socket I/O (mDNS, RTSP/HTTP
//    server, TCP mirror video, UDP audio/control/timing).
//  - All protocol state, cryptography, plist parsing, framing, and media
//    decoding/rendering execute on TaskRunners created via TaskRunnerFactory.
class AirPlaySink {
 public:
  AirPlaySink();
  ~AirPlaySink();

  AirPlaySink(const AirPlaySink&) = delete;
  AirPlaySink& operator=(const AirPlaySink&) = delete;

  status_t Initialize(const AirPlayConfig& config);
  status_t Start();
  void Stop();
  void Shutdown();

  void Disconnect();

  void SetObserver(AirPlayObserver* observer);
  void SetPipelineListener(AirPlayPipeline::Listener* listener);
  void SetVideoRender(std::shared_ptr<media::VideoRender> video_render);
  void SetFreerun(bool freerun);
  bool freerun() const;

  AirPlaySinkState state() const {
    return state_.load(std::memory_order_acquire);
  }
  uint16_t server_port() const { return server_ ? server_->local_port() : 0; }
  AirPlayMediaStats GetStats() const;
  const AirPlayCapabilities* capabilities() const {
    return capabilities_.get();
  }

 private:
  void SetState(AirPlaySinkState new_state);
  status_t StartMdnsAdvertising();
  void StopMdnsAdvertising();

  // Invoked on control_runner_.
  void OnServerConnected(uint64_t conn_id,
                         const base::net::SocketAddress& remote_addr);
  void OnServerRequest(uint64_t conn_id,
                       const base::net::SocketAddress& remote_addr,
                       AirPlayRequest request);
  void OnServerDisconnected(uint64_t conn_id);

  AirPlayConfig config_;
  std::array<uint8_t, 6> hw_address_{};
  Ed25519KeyPair identity_;
  std::unique_ptr<AirPlayCapabilities> capabilities_;

  // Shared network I/O reactor (owned only when config_.io_thread == nullptr).
  std::unique_ptr<base::net::SocketThread> owned_io_thread_;
  base::net::SocketThread* io_thread_ = nullptr;

  std::unique_ptr<base::TaskRunnerFactory> owned_task_runner_factory_;
  base::TaskRunnerFactory* task_runner_factory_ = nullptr;
  std::unique_ptr<base::TaskRunner> control_runner_;

  // Shared mDNS manager (owned only when config_.mdns_manager == nullptr).
  std::unique_ptr<base::net::mdns::MdnsManager> owned_mdns_manager_;
  base::net::mdns::MdnsManager* mdns_manager_ = nullptr;
  std::unique_ptr<base::net::mdns::MdnsRegistration> airplay_reg_;
  std::unique_ptr<base::net::mdns::MdnsRegistration> raop_reg_;

  std::unique_ptr<AirPlayPipeline> pipeline_;
  std::unique_ptr<AirPlayServer> server_;

  // Mutated exclusively on control_runner_.
  std::map<uint64_t, std::unique_ptr<AirPlaySession>> sessions_;
  uint64_t active_streaming_conn_id_ = 0;

  mutable std::mutex observer_mutex_;
  AirPlayObserver* observer_ = nullptr;

  std::atomic<AirPlaySinkState> state_{AirPlaySinkState::kUninitialized};
  bool initialized_ = false;
  bool started_ = false;
};

}  // namespace airplay
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_AIRPLAY_AIRPLAY_SINK_H_
