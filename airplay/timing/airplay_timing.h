/*
 * airplay_timing.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_AIRPLAY_TIMING_AIRPLAY_TIMING_H_
#define AV_CAST_AIRPLAY_TIMING_AIRPLAY_TIMING_H_

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

#include "base/errors.h"
#include "base/net/async_udp_socket.h"
#include "base/net/socket_address.h"
#include "base/net/socket_thread.h"
#include "base/task_util/task_runner.h"
#include "base/third_party/sigslot/sigslot.h"

namespace ave {
namespace cast {
namespace airplay {

// AirPlay NTP timing synchronization client over UDP.
// Socket I/O runs on the shared SocketThread (io_thread); timer scheduling and
// offset estimation run on a dedicated TaskRunner.
class AirPlayTiming : public sigslot::has_slots<> {
 public:
  AirPlayTiming(base::net::SocketThread* io_thread,
                std::unique_ptr<base::TaskRunner> runner);
  ~AirPlayTiming() override;

  AirPlayTiming(const AirPlayTiming&) = delete;
  AirPlayTiming& operator=(const AirPlayTiming&) = delete;

  // Starts the UDP timing socket on |preferred_port| (0 = ephemeral) and
  // optionally begins periodic NTP queries to |remote_addr| if its port > 0.
  status_t Start(const base::net::SocketAddress& remote_addr,
                 uint16_t preferred_port = 0);
  void Stop();

  uint16_t local_port() const { return local_port_; }
  bool is_synced() const { return synced_.load(std::memory_order_acquire); }
  int64_t clock_offset_us() const {
    return offset_us_.load(std::memory_order_acquire);
  }

  // Converts a remote NTP Q32.32 timestamp into local monotonic microseconds.
  // For mirror video, AirPlay omits the 1900->1970 epoch offset in the 128-byte
  // header; set |is_mirror_video| = true to compensate automatically.
  int64_t ConvertRemoteNtpToLocalUs(uint64_t remote_ntp_q32,
                                    bool is_mirror_video) const;

  static uint64_t NowMonotonicUs();
  static uint64_t MicrosToNtpQ32(uint64_t us);
  static uint64_t NtpQ32ToMicros(uint64_t ntp_q32);

 private:
  void ScheduleNextSync(uint64_t delay_us);
  void SendTimingRequest();
  void OnReadPacket(base::net::AsyncPacketSocket* socket,
                    const uint8_t* data,
                    size_t size,
                    const base::net::SocketAddress& remote_addr,
                    int64_t packet_time_us);
  void HandleTimingResponse(const uint8_t* data,
                            size_t size,
                            uint64_t recv_local_us);

  base::net::SocketThread* io_thread_;
  base::net::SocketAddress remote_addr_;
  std::unique_ptr<base::net::AsyncUDPSocket> socket_;
  uint16_t local_port_ = 0;

  std::atomic<bool> running_{false};
  std::atomic<bool> synced_{false};
  std::atomic<int64_t> offset_us_{0};
  std::atomic<uint64_t> last_t1_sent_{0};
  std::shared_ptr<std::atomic<bool>> alive_;

  // Declared last so pending tasks finish before member teardown.
  std::unique_ptr<base::TaskRunner> runner_;
};

}  // namespace airplay
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_AIRPLAY_TIMING_AIRPLAY_TIMING_H_
