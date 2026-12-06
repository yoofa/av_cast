/*
 * raop_control.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_AIRPLAY_AUDIO_RAOP_CONTROL_H_
#define AV_CAST_AIRPLAY_AUDIO_RAOP_CONTROL_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

#include "base/errors.h"
#include "base/net/async_udp_socket.h"
#include "base/net/socket_address.h"
#include "base/net/socket_thread.h"
#include "base/task_util/task_runner.h"
#include "base/third_party/sigslot/sigslot.h"

namespace ave {
namespace cast {
namespace airplay {

struct RaopSyncInfo {
  uint32_t sync_rtp_timestamp = 0;
  uint64_t remote_ntp_q32 = 0;
  uint32_t next_rtp_timestamp = 0;
};

// Handles RAOP UDP control channel:
//  - Incoming 0x54 sync packets (RTP <-> NTP mapping)
//  - Incoming 0x56 retransmitted audio RTP packets (payload starts at offset 4)
//  - Outgoing 0x55 (0x80 0xd5) retransmit requests
// All socket I/O runs on the shared SocketThread; callbacks run on rx_runner_.
class RaopControl : public sigslot::has_slots<> {
 public:
  struct Callbacks {
    std::function<void(const RaopSyncInfo&)> on_sync;
    std::function<void(const uint8_t* rtp_packet, size_t size)>
        on_resent_packet;
  };

  RaopControl(base::net::SocketThread* io_thread,
              base::TaskRunner* rx_runner,
              Callbacks callbacks);
  ~RaopControl() override;

  RaopControl(const RaopControl&) = delete;
  RaopControl& operator=(const RaopControl&) = delete;

  status_t Start(const base::net::SocketAddress& remote_control_addr,
                 uint16_t preferred_port = 0);
  void Stop();

  // Sends an 8-byte RAOP retransmit request (0x80 0xd5 ...) on io_thread_.
  void RequestRetransmit(uint16_t first_seq, uint16_t count);

  uint16_t local_port() const { return local_port_; }

 private:
  void OnReadPacket(base::net::AsyncPacketSocket* socket,
                    const uint8_t* data,
                    size_t size,
                    const base::net::SocketAddress& remote_addr,
                    int64_t packet_time_us);
  void HandleControlPacket(const uint8_t* data, size_t size);

  base::net::SocketThread* io_thread_;
  base::TaskRunner* rx_runner_;
  Callbacks callbacks_;

  base::net::SocketAddress remote_addr_;
  bool learned_remote_addr_ = false;
  std::unique_ptr<base::net::AsyncUDPSocket> socket_;
  uint16_t local_port_ = 0;

  std::atomic<uint16_t> control_seq_{0};
  std::atomic<bool> running_{false};
  std::shared_ptr<std::atomic<bool>> alive_;
};

}  // namespace airplay
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_AIRPLAY_AUDIO_RAOP_CONTROL_H_
