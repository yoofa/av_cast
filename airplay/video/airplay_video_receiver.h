/*
 * airplay_video_receiver.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_AIRPLAY_VIDEO_AIRPLAY_VIDEO_RECEIVER_H_
#define AV_CAST_AIRPLAY_VIDEO_AIRPLAY_VIDEO_RECEIVER_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

#include "av_cast/airplay/auth/airplay_crypto.h"
#include "av_cast/airplay/video/mirror_packet.h"
#include "base/errors.h"
#include "base/net/async_tcp_socket.h"
#include "base/net/socket.h"
#include "base/net/socket_thread.h"
#include "base/task_util/task_runner.h"
#include "base/third_party/sigslot/sigslot.h"

namespace ave {
namespace cast {
namespace airplay {

// Receives encrypted AirPlay Screen Mirroring video over a TCP socket on the
// shared SocketThread (io_thread), then offloads framing, AES-128-CTR
// decryption, and AVCC/HVCC -> Annex-B conversion to a dedicated TaskRunner.
class AirPlayVideoReceiver : public sigslot::has_slots<> {
 public:
  struct Callbacks {
    std::function<void(const MirrorCodecConfig&)> on_codec_config;
    std::function<void(MirrorVideoFrame)> on_video_frame;
    std::function<void()> on_video_paused;
    std::function<void()> on_video_resumed;
    std::function<void()> on_disconnected;
  };

  AirPlayVideoReceiver(base::net::SocketThread* io_thread,
                       std::unique_ptr<base::TaskRunner> rx_runner,
                       const Aes128Key& aes_key,
                       const Aes128Key& aes_iv,
                       Callbacks callbacks);
  ~AirPlayVideoReceiver() override;

  AirPlayVideoReceiver(const AirPlayVideoReceiver&) = delete;
  AirPlayVideoReceiver& operator=(const AirPlayVideoReceiver&) = delete;

  // Starts listening on |preferred_port| (0 picks an ephemeral OS port).
  status_t Start(uint16_t preferred_port = 0);
  void Stop();

  uint16_t local_port() const { return local_port_; }
  bool is_running() const { return running_.load(std::memory_order_acquire); }

  // Feeds raw TCP stream bytes directly into the parser (for unit testing).
  status_t FeedRawBytes(const uint8_t* data, size_t size);

 private:
  // All socket callbacks run on io_thread_.
  void OnListenReadEvent(base::net::Socket* socket);
  void OnClientReadPacket(base::net::AsyncPacketSocket* socket,
                          const uint8_t* data,
                          size_t size,
                          const base::net::SocketAddress& remote_addr,
                          int64_t packet_time_us);
  void OnClientClose(base::net::AsyncPacketSocket* socket, int32_t error);
  void CloseClientSocketOnIoThread(base::net::AsyncPacketSocket* expected);

  base::net::SocketThread* io_thread_;
  Callbacks callbacks_;

  std::unique_ptr<MirrorPacketParser> parser_;

  // Owned and mutated exclusively on io_thread_.
  std::unique_ptr<base::net::Socket> listen_socket_;
  std::unique_ptr<base::net::AsyncTCPSocket> client_socket_;

  uint16_t local_port_ = 0;
  std::atomic<bool> running_{false};
  std::shared_ptr<std::atomic<bool>> alive_;

  // Declared last so its tasks finish before parser_ and callbacks_ are torn
  // down.
  std::unique_ptr<base::TaskRunner> rx_runner_;
};

}  // namespace airplay
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_AIRPLAY_VIDEO_AIRPLAY_VIDEO_RECEIVER_H_
