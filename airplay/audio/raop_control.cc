/*
 * raop_control.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/airplay/audio/raop_control.h"

#include <sys/socket.h>

#include <array>
#include <utility>
#include <vector>

#include "base/logging.h"

namespace ave {
namespace cast {
namespace airplay {

namespace {

uint32_t ReadBe32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24U) |
         (static_cast<uint32_t>(p[1]) << 16U) |
         (static_cast<uint32_t>(p[2]) << 8U) | static_cast<uint32_t>(p[3]);
}

uint64_t ReadBe64(const uint8_t* p) {
  uint64_t v = 0;
  for (size_t i = 0; i < 8; ++i) {
    v = (v << 8U) | static_cast<uint64_t>(p[i]);
  }
  return v;
}

}  // namespace

RaopControl::RaopControl(base::net::SocketThread* io_thread,
                         base::TaskRunner* rx_runner,
                         Callbacks callbacks)
    : io_thread_(io_thread),
      rx_runner_(rx_runner),
      callbacks_(std::move(callbacks)),
      alive_(std::make_shared<std::atomic<bool>>(true)) {}

RaopControl::~RaopControl() {
  Stop();
}

status_t RaopControl::Start(const base::net::SocketAddress& remote_control_addr,
                            uint16_t preferred_port) {
  if (running_.load(std::memory_order_acquire)) {
    return OK;
  }
  if (io_thread_ == nullptr || rx_runner_ == nullptr) {
    return BAD_VALUE;
  }

  remote_addr_ = remote_control_addr;
  learned_remote_addr_ = (remote_addr_.port() > 0);
  alive_->store(true, std::memory_order_release);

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
    udp->SignalReadPacket.connect(this, &RaopControl::OnReadPacket);
    socket_.reset(udp);
  });

  if (status != OK) {
    return status;
  }

  local_port_ = bound_port;
  running_.store(true, std::memory_order_release);
  AVE_LOG(LS_INFO) << "RaopControl listening on UDP port " << local_port_;
  return OK;
}

void RaopControl::Stop() {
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

void RaopControl::RequestRetransmit(uint16_t first_seq, uint16_t count) {
  if (!running_.load(std::memory_order_acquire) || count == 0) {
    return;
  }

  const uint16_t req_seq = control_seq_.fetch_add(1, std::memory_order_relaxed);
  std::array<uint8_t, 8> packet{};
  packet[0] = 0x80;
  packet[1] = 0x55U | 0x80U;  // 0xd5
  packet[2] = static_cast<uint8_t>((req_seq >> 8U) & 0xFFU);
  packet[3] = static_cast<uint8_t>(req_seq & 0xFFU);
  packet[4] = static_cast<uint8_t>((first_seq >> 8U) & 0xFFU);
  packet[5] = static_cast<uint8_t>(first_seq & 0xFFU);
  packet[6] = static_cast<uint8_t>((count >> 8U) & 0xFFU);
  packet[7] = static_cast<uint8_t>(count & 0xFFU);

  auto alive = alive_;
  io_thread_->PostTask([this, alive, packet]() {
    if (!alive->load(std::memory_order_acquire) || socket_ == nullptr ||
        !learned_remote_addr_ || remote_addr_.port() == 0) {
      return;
    }
    (void)socket_->SendTo(packet.data(), packet.size(), remote_addr_);
  });
}

void RaopControl::OnReadPacket(base::net::AsyncPacketSocket* socket,
                               const uint8_t* data,
                               size_t size,
                               const base::net::SocketAddress& remote_addr,
                               int64_t /*packet_time_us*/) {
  if (socket != socket_.get() || data == nullptr || size < 4) {
    return;
  }
  if (!alive_->load(std::memory_order_acquire)) {
    return;
  }
  if (!learned_remote_addr_ && remote_addr.port() > 0) {
    remote_addr_ = remote_addr;
    learned_remote_addr_ = true;
  }

  std::vector<uint8_t> pkt(data, data + size);
  auto alive = alive_;
  rx_runner_->PostTask([this, alive, bytes = std::move(pkt)]() {
    if (!alive->load(std::memory_order_acquire)) {
      return;
    }
    HandleControlPacket(bytes.data(), bytes.size());
  });
}

void RaopControl::HandleControlPacket(const uint8_t* data, size_t size) {
  if (size < 4) {
    return;
  }
  const uint8_t type = data[1] & 0x7FU;
  if (type == 0x54 && size >= 20) {
    RaopSyncInfo info;
    info.sync_rtp_timestamp = ReadBe32(data + 4);
    info.remote_ntp_q32 = ReadBe64(data + 8);
    info.next_rtp_timestamp = ReadBe32(data + 16);
    if (callbacks_.on_sync) {
      callbacks_.on_sync(info);
    }
  } else if (type == 0x56 && size >= 16) {
    // Resent RTP packet starts at byte offset 4.
    if (callbacks_.on_resent_packet) {
      callbacks_.on_resent_packet(data + 4, size - 4);
    }
  }
}

}  // namespace airplay
}  // namespace cast
}  // namespace ave
