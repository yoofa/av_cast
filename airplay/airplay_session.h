/*
 * airplay_session.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_AIRPLAY_AIRPLAY_SESSION_H_
#define AV_CAST_AIRPLAY_AIRPLAY_SESSION_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "av_cast/airplay/airplay_capabilities.h"
#include "av_cast/airplay/airplay_config.h"
#include "av_cast/airplay/airplay_pipeline.h"
#include "av_cast/airplay/airplay_server.h"
#include "av_cast/airplay/audio/airplay_audio_receiver.h"
#include "av_cast/airplay/auth/airplay_crypto.h"
#include "av_cast/airplay/auth/airplay_pairing.h"
#include "av_cast/airplay/timing/airplay_timing.h"
#include "av_cast/airplay/video/airplay_video_receiver.h"
#include "base/net/socket_address.h"
#include "base/net/socket_thread.h"
#include "base/task_util/task_runner_factory.h"

namespace ave {
namespace cast {
namespace airplay {

// Per-client AirPlay Screen Mirroring & RAOP RTSP/HTTP control session.
// All public methods are invoked strictly on AirPlaySink's control TaskRunner.
class AirPlaySession {
 public:
  struct Callbacks {
    std::function<void(AirPlaySinkState)> on_state_changed;
    std::function<void(const AirPlayClientInfo&)> on_client_connected;
    std::function<void(const AirPlayClientInfo&)> on_client_disconnected;
    std::function<void(int width, int height, const std::string& mime)>
        on_video_format_changed;
    std::function<void(float volume_db)> on_volume_changed;
  };

  AirPlaySession(uint64_t conn_id,
                 const base::net::SocketAddress& remote_addr,
                 AirPlayConfig config,
                 const AirPlayCapabilities* capabilities,
                 const Ed25519KeyPair* server_identity,
                 base::net::SocketThread* io_thread,
                 base::TaskRunnerFactory* task_runner_factory,
                 AirPlayPipeline* pipeline,
                 Callbacks callbacks);
  ~AirPlaySession();

  AirPlaySession(const AirPlaySession&) = delete;
  AirPlaySession& operator=(const AirPlaySession&) = delete;

  // Handles one parsed RTSP/HTTP request and returns the serialized response.
  AirPlayResponse HandleRequest(const AirPlayRequest& request);

  // Stops all media/timing receivers and notifies disconnection if connected.
  void Close();

  uint64_t conn_id() const { return conn_id_; }
  const AirPlayClientInfo& client_info() const { return client_info_; }
  bool is_streaming() const {
    return video_receiver_ != nullptr || audio_receiver_ != nullptr;
  }

  uint16_t mirror_port() const {
    return video_receiver_ ? video_receiver_->local_port() : 0;
  }
  uint16_t audio_data_port() const {
    return audio_receiver_ ? audio_receiver_->data_port() : 0;
  }
  uint16_t audio_control_port() const {
    return audio_receiver_ ? audio_receiver_->control_port() : 0;
  }
  uint16_t timing_port() const { return timing_ ? timing_->local_port() : 0; }

 private:
  AirPlayResponse HandleGetInfo(const AirPlayRequest& req);
  AirPlayResponse HandlePairSetup(const AirPlayRequest& req);
  AirPlayResponse HandlePairVerify(const AirPlayRequest& req);
  AirPlayResponse HandleFpSetup(const AirPlayRequest& req);
  AirPlayResponse HandleOptions(const AirPlayRequest& req);
  AirPlayResponse HandleSetup(const AirPlayRequest& req);
  AirPlayResponse HandleRecord(const AirPlayRequest& req);
  AirPlayResponse HandleGetParameter(const AirPlayRequest& req);
  AirPlayResponse HandleSetParameter(const AirPlayRequest& req);
  AirPlayResponse HandleFlush(const AirPlayRequest& req);
  AirPlayResponse HandleTeardown(const AirPlayRequest& req);

  AirPlayResponse MakeBaseResponse(const AirPlayRequest& req,
                                   int status_code = 200,
                                   const char* reason = "OK") const;
  void StopVideo();
  void StopAudio();
  void StopTiming();

  uint64_t conn_id_ = 0;
  base::net::SocketAddress remote_addr_;
  AirPlayConfig config_;
  const AirPlayCapabilities* capabilities_;
  base::net::SocketThread* io_thread_;
  base::TaskRunnerFactory* task_runner_factory_;
  AirPlayPipeline* pipeline_;
  Callbacks callbacks_;

  AirPlayPairing pairing_;
  AirPlayClientInfo client_info_;
  bool client_notified_ = false;
  bool session_keys_ready_ = false;
  Aes128Key session_aes_key_{};
  Aes128Key session_aes_iv_{};
  float volume_db_ = 0.0f;

  std::unique_ptr<AirPlayTiming> timing_;
  std::unique_ptr<AirPlayVideoReceiver> video_receiver_;
  std::unique_ptr<AirPlayAudioReceiver> audio_receiver_;
};

}  // namespace airplay
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_AIRPLAY_AIRPLAY_SESSION_H_
