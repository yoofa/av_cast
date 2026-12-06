/*
 * airplay_timing.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/airplay/timing/airplay_timing.h"

#include <sys/socket.h>

#include <array>
#include <chrono>
#include <utility>
#include <vector>

#include "base/logging.h"

namespace ave {
namespace cast {
namespace airplay {

namespace {

constexpr uint64_t kInitialSyncIntervalUs = 1000000ULL;  // 1s
constexpr uint64_t kSteadySyncIntervalUs = 3000000ULL;   // 3s
constexpr uint64_t kSeconds1900To1970 = 2208988800ULL;
constexpr uint64_t kMicrosPerSecond = 1000000ULL;

void WriteBe64(uint8_t* dst, uint64_t val) {
  for (int i = 7; i >= 0; --i) {
    dst[7 - i] =
        static_cast<uint8_t>((val >> (static_cast<unsigned>(i) * 8U)) & 0xFFU);
  }
}

uint64_t ReadBe64(const uint8_t* src) {
  uint64_t val = 0;
  for (size_t i = 0; i < 8; ++i) {
    val = (val << 8U) | static_cast<uint64_t>(src[i]);
  }
  return val;
}

}  // namespace

AirPlayTiming::AirPlayTiming(base::net::SocketThread* io_thread,
                             std::unique_ptr<base::TaskRunner> runner)
    : io_thread_(io_thread),
      alive_(std::make_shared<std::atomic<bool>>(true)),
      runner_(std::move(runner)) {}

AirPlayTiming::~AirPlayTiming() {
  Stop();
}

uint64_t AirPlayTiming::NowMonotonicUs() {
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(now).count());
}

uint64_t AirPlayTiming::MicrosToNtpQ32(uint64_t us) {
  const uint64_t secs = us / kMicrosPerSecond;
  const uint64_t rem_us = us % kMicrosPerSecond;
  const uint64_t frac = (rem_us << 32U) / kMicrosPerSecond;
  return (secs << 32U) | (frac & 0xFFFFFFFFULL);
}

uint64_t AirPlayTiming::NtpQ32ToMicros(uint64_t ntp_q32) {
  const uint64_t secs = ntp_q32 >> 32U;
  const uint64_t frac = ntp_q32 & 0xFFFFFFFFULL;
  const uint64_t us = (frac * kMicrosPerSecond) >> 32U;
  return secs * kMicrosPerSecond + us;
}

status_t AirPlayTiming::Start(const base::net::SocketAddress& remote_addr,
                              uint16_t preferred_port) {
  if (running_.load(std::memory_order_acquire)) {
    return OK;
  }
  if (io_thread_ == nullptr || runner_ == nullptr) {
    return BAD_VALUE;
  }

  remote_addr_ = remote_addr;
  alive_->store(true, std::memory_order_release);
  synced_.store(false, std::memory_order_release);
  offset_us_.store(0, std::memory_order_release);

  status_t status = OK;
  uint16_t bound_port = 0;

  io_thread_->Invoke([this, preferred_port, &status, &bound_port]() {
    base::net::Socket* raw_sock =
        io_thread_->socket_server()->CreateSocket(AF_INET, SOCK_DGRAM);
    if (raw_sock == nullptr) {
      status = NO_MEMORY;
      return;
    }
    const base::net::SocketAddress bind_addr("0.0.0.0", preferred_port);
    base::net::AsyncUDPSocket* udp =
        base::net::AsyncUDPSocket::Create(raw_sock, bind_addr);
    if (udp == nullptr) {
      status = UNKNOWN_ERROR;
      return;
    }
    bound_port = udp->GetLocalAddress().port();
    udp->SignalReadPacket.connect(this, &AirPlayTiming::OnReadPacket);
    socket_.reset(udp);
  });

  if (status != OK) {
    return status;
  }

  local_port_ = bound_port;
  running_.store(true, std::memory_order_release);

  AVE_LOG(LS_INFO) << "AirPlayTiming listening on UDP port " << local_port_
                   << " remote=" << remote_addr_.ToString();

  if (remote_addr_.port() > 0) {
    ScheduleNextSync(0);
  }
  return OK;
}

void AirPlayTiming::Stop() {
  alive_->store(false, std::memory_order_release);
  const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
  if (!was_running && socket_ == nullptr) {
    return;
  }

  if (io_thread_ != nullptr) {
    io_thread_->Invoke([this]() {
      if (socket_) {
        socket_->SignalReadPacket.disconnect(this);
        socket_->Close();
        socket_.reset();
      }
    });
  }
  local_port_ = 0;
}

int64_t AirPlayTiming::ConvertRemoteNtpToLocalUs(uint64_t remote_ntp_q32,
                                                 bool is_mirror_video) const {
  uint64_t adjusted_ntp = remote_ntp_q32;
  if (is_mirror_video) {
    // Mirror packets carry raw Q32.32 without the 1900->1970 epoch offset that
    // iOS NTP responses include.
    adjusted_ntp += (kSeconds1900To1970 << 32U);
  }
  const auto remote_us = static_cast<int64_t>(NtpQ32ToMicros(adjusted_ntp));
  if (!synced_.load(std::memory_order_acquire)) {
    return static_cast<int64_t>(NowMonotonicUs());
  }
  return remote_us - offset_us_.load(std::memory_order_acquire);
}

void AirPlayTiming::ScheduleNextSync(uint64_t delay_us) {
  auto alive = alive_;
  auto task = [this, alive]() {
    if (!alive->load(std::memory_order_acquire) ||
        !running_.load(std::memory_order_acquire)) {
      return;
    }
    SendTimingRequest();
    const uint64_t next_delay = synced_.load(std::memory_order_acquire)
                                    ? kSteadySyncIntervalUs
                                    : kInitialSyncIntervalUs;
    ScheduleNextSync(next_delay);
  };

  if (delay_us == 0) {
    runner_->PostTask(std::move(task));
  } else {
    runner_->PostDelayedTask(std::move(task), delay_us);
  }
}

void AirPlayTiming::SendTimingRequest() {
  if (remote_addr_.port() == 0) {
    return;
  }

  std::array<uint8_t, 32> req{};
  req[0] = 0x80;
  req[1] = 0xd2;
  req[2] = 0x00;
  req[3] = 0x07;

  const uint64_t t1 = MicrosToNtpQ32(NowMonotonicUs());
  WriteBe64(req.data() + 24, t1);
  last_t1_sent_.store(t1, std::memory_order_release);

  auto alive = alive_;
  const base::net::SocketAddress dest = remote_addr_;
  io_thread_->PostTask([this, alive, req, dest]() {
    if (!alive->load(std::memory_order_acquire) || socket_ == nullptr) {
      return;
    }
    (void)socket_->SendTo(req.data(), req.size(), dest);
  });
}

void AirPlayTiming::OnReadPacket(base::net::AsyncPacketSocket* socket,
                                 const uint8_t* data,
                                 size_t size,
                                 const base::net::SocketAddress& /*remote*/,
                                 int64_t /*packet_time_us*/) {
  if (socket != socket_.get() || data == nullptr || size < 32) {
    return;
  }
  if (!alive_->load(std::memory_order_acquire)) {
    return;
  }

  const uint64_t recv_local_us = NowMonotonicUs();
  std::vector<uint8_t> pkt(data, data + size);
  auto alive = alive_;
  runner_->PostTask([this, alive, bytes = std::move(pkt), recv_local_us]() {
    if (!alive->load(std::memory_order_acquire)) {
      return;
    }
    HandleTimingResponse(bytes.data(), bytes.size(), recv_local_us);
  });
}

void AirPlayTiming::HandleTimingResponse(const uint8_t* data,
                                         size_t size,
                                         uint64_t recv_local_us) {
  if (size < 32) {
    return;
  }
  // Expected NTP timing response payload type: 0x53 (0xd3 with marker bit).
  if ((data[1] & 0x7FU) != 0x53) {
    return;
  }

  const uint64_t t1 = ReadBe64(data + 8);
  const uint64_t t2 = ReadBe64(data + 16);
  const uint64_t t3 = ReadBe64(data + 24);
  const uint64_t t4 = MicrosToNtpQ32(recv_local_us);

  // Convert differences to signed microseconds to avoid Q32.32 overflow.
  const int64_t d1 = static_cast<int64_t>(NtpQ32ToMicros(t2)) -
                     static_cast<int64_t>(NtpQ32ToMicros(t1));
  const int64_t d2 = static_cast<int64_t>(NtpQ32ToMicros(t3)) -
                     static_cast<int64_t>(NtpQ32ToMicros(t4));
  // Remote clock minus local clock: offset = ((t2 - t1) + (t3 - t4)) / 2
  const int64_t sample_offset = (d1 + d2) / 2;

  if (!synced_.load(std::memory_order_acquire)) {
    offset_us_.store(sample_offset, std::memory_order_release);
    synced_.store(true, std::memory_order_release);
    AVE_LOG(LS_INFO) << "AirPlayTiming initial NTP sync complete, offset_us="
                     << sample_offset;
  } else {
    // Exponential moving average (alpha = 0.25) to smooth jitter.
    const int64_t prev = offset_us_.load(std::memory_order_acquire);
    const int64_t smoothed = prev + (sample_offset - prev) / 4;
    offset_us_.store(smoothed, std::memory_order_release);
  }
}

}  // namespace airplay
}  // namespace cast
}  // namespace ave
