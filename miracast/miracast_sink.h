/*
 * miracast_sink.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_MIRACAST_MIRACAST_SINK_H_
#define AV_CAST_MIRACAST_MIRACAST_SINK_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "av_cast/miracast/miracast_config.h"
#include "av_cast/miracast/miracast_observer.h"
#include "av_cast/miracast/miracast_pipeline.h"
#include "av_cast/miracast/miracast_session.h"
#include "base/errors.h"
#include "base/net/wifi_p2p/wifi_p2p_manager.h"
#include "base/net/wifi_p2p/wifi_p2p_observer.h"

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

// Top-level entry point for a Miracast (Wi-Fi Display) Sink.
// Coordinates:
//   - Local WFD Sink Device Info publication via base::WifiP2pManager
//   - Wi-Fi Direct peer discovery, listen, and connection lifecycle
//   - MiracastSession creation/teardown (RTSP M1-M16 control plane)
//   - MiracastPipeline creation/teardown (UDP RTP + MPEG-2 TS data plane)
//   - State and event delivery to MiracastObserver
class MiracastSink : private base::WifiP2pObserver,
                     private MiracastSession::Listener,
                     private MiracastPipeline::Listener {
 public:
  explicit MiracastSink(MiracastConfig config = {});

  // Testing/dependency-injection constructor allowing custom WifiP2pManager.
  MiracastSink(MiracastConfig config,
               std::unique_ptr<base::WifiP2pManager> p2p_manager);

  ~MiracastSink() override;

  MiracastSink(const MiracastSink&) = delete;
  MiracastSink& operator=(const MiracastSink&) = delete;

  // Initializes the underlying WifiP2pManager and publishes WFD Sink IEs.
  status_t Initialize();

  // Stops any active session/pipeline and shuts down WifiP2pManager.
  // Guaranteed no observer or media-sink callbacks execute after Shutdown().
  void Shutdown();

  // Makes the Sink discoverable and ready to accept Miracast Source
  // connections (starts P2P listen and optional active discovery).
  status_t Start();

  // Tears down active casting and stops P2P listen/discovery.
  status_t Stop();

  // Initiates a Wi-Fi Direct connection to a discovered Miracast Source.
  status_t Connect(const std::string& peer_address);

  // Authorizes an inbound Wi-Fi Direct connection request.
  status_t AcceptConnection(const std::string& peer_address,
                            const std::string& pin = "");

  // Tears down the current Miracast session and disconnects Wi-Fi Direct.
  status_t Disconnect();

  // Directly starts a Miracast RTSP+RTP session against a known Source IP/port
  // (bypassing Wi-Fi Direct, useful for LAN/loopback testing).
  status_t StartSessionDirect(const std::string& peer_ip,
                              uint16_t rtsp_port = kDefaultWfdRtspPort);

  // Runtime session controls.
  status_t RequestIdr();
  status_t Pause();
  status_t Resume();

  // Registers or clears the control-plane observer (synchronously detached on
  // nullptr).
  void SetObserver(MiracastObserver* observer);

  // Registers or clears the media-plane frame/TS listener (synchronously
  // detached on nullptr).
  void SetMediaSink(MiracastPipeline::Listener* sink);

  // Injects or updates media decoding & playback components (from media/).
  // SetCodecFactory / SetAudioDevice take effect on the next started pipeline;
  // SetVideoRender and SetFreerun also update any currently running pipeline.
  void SetCodecFactory(std::shared_ptr<media::CodecFactory> codec_factory);
  void SetVideoRender(std::shared_ptr<media::VideoRender> video_render);
  void SetAudioDevice(std::shared_ptr<media::AudioDevice> audio_device);
  void SetFreerun(bool freerun);
  bool freerun() const;

  MiracastSinkState GetState() const;
  std::vector<MiracastPeer> GetPeers() const;
  std::optional<WfdSessionParameters> GetNegotiatedParameters() const;
  MiracastMediaStats GetMediaStats() const;
  base::WifiP2pLocalDevice GetLocalDevice() const;

 private:
  // base::WifiP2pObserver (called on control_runner_).
  void OnPeersChanged(const std::vector<base::WifiP2pPeer>& peers) override;
  void OnConnectionRequested(
      const base::WifiP2pConnectionRequest& request) override;
  void OnGroupStarted(const base::WifiP2pGroup& group) override;
  void OnConnectionReady(const base::WifiP2pConnection& connection) override;
  void OnDisconnected() override;
  void OnError(status_t error) override;

  // MiracastSession::Listener (called on control_runner_).
  void OnSessionStateChanged(MiracastSessionState state) override;
  void OnParametersNegotiated(const WfdSessionParameters& params) override;
  void OnTransportNegotiated(const WfdTransportInfo& transport) override;
  void OnStandbyRequested() override;
  void OnSessionError(status_t error, const std::string& detail) override;
  void OnSessionClosed() override;

  // MiracastPipeline::Listener (called on MiracastPipeline's demux_runner_).
  void OnPacketLoss(uint32_t lost_packets) override;
  void OnTsPacket(const uint8_t* ts_packet, size_t size) override;
  void OnVideoFormatChanged(
      const std::shared_ptr<media::MediaMeta>& format) override;
  void OnAudioFormatChanged(
      const std::shared_ptr<media::MediaMeta>& format) override;
  void OnVideoFrame(const std::shared_ptr<media::MediaFrame>& frame) override;
  void OnAudioFrame(const std::shared_ptr<media::MediaFrame>& frame) override;
  void OnPipelineError(status_t error) override;

  status_t PublishWfdAvailabilityOnThread(bool session_available);
  void PauseP2pListenOnThread();
  void ResumeP2pListenOnThread();
  status_t StartSessionAndPipelineOnThread(const std::string& peer_ip,
                                           uint16_t rtsp_port);
  void TeardownSessionAndPipelineOnThread();
  uint16_t ResolvePeerRtspPortOnThread(const std::string& peer_device_address);
  void TransitionStateOnThread(MiracastSinkState new_state);
  void NotifyErrorOnThread(status_t error, const std::string& detail);
  void EnsureThreadsInitialized();
  void ReleaseThreads();
  void RunOnControlThreadSync(std::function<void()> task);

  MiracastConfig config_;
  std::unique_ptr<base::net::SocketThread> owned_io_thread_;
  base::net::SocketThread* io_thread_ = nullptr;
  std::unique_ptr<base::TaskRunnerFactory> owned_task_runner_factory_;
  base::TaskRunnerFactory* task_runner_factory_ = nullptr;
  std::unique_ptr<base::TaskRunner> control_runner_;
  std::shared_ptr<std::atomic<bool>> alive_;

  std::unique_ptr<base::WifiP2pManager> injected_p2p_manager_;
  std::unique_ptr<base::WifiP2pManager> p2p_manager_;
  std::unique_ptr<MiracastSession> session_;
  std::unique_ptr<MiracastPipeline> pipeline_;

  // Thread-safe snapshots.
  mutable std::mutex snapshot_mutex_;
  MiracastSinkState state_snapshot_ = MiracastSinkState::kUninitialized;
  std::vector<MiracastPeer> peers_snapshot_;
  std::optional<WfdSessionParameters> negotiated_params_snapshot_;
  bool freerun_snapshot_ = true;

  // Control-thread-only state.
  MiracastObserver* observer_ = nullptr;
  MiracastSinkState state_ = MiracastSinkState::kUninitialized;
  bool initialized_ = false;
  bool started_ = false;
  bool p2p_connected_ = false;
  bool p2p_listening_ = false;
  bool p2p_discovering_ = false;
  std::vector<MiracastPeer> peers_;

  // Protected for safe media-thread callback dispatch.
  std::mutex media_sink_mutex_;
  MiracastPipeline::Listener* media_sink_ = nullptr;
};

}  // namespace miracast
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_MIRACAST_MIRACAST_SINK_H_
