/*
 * airplay_video_receiver.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/airplay/video/airplay_video_receiver.h"

#include <sys/socket.h>

#include <utility>
#include <vector>

#include "base/logging.h"

namespace ave {
namespace cast {
namespace airplay {

namespace {
constexpr int32_t kVideoListenBacklog = 4;
constexpr int32_t kVideoRecvBufBytes = 2 * 1024 * 1024;
}  // namespace

AirPlayVideoReceiver::AirPlayVideoReceiver(
    base::net::SocketThread* io_thread,
    std::unique_ptr<base::TaskRunner> rx_runner,
    const Aes128Key& aes_key,
    const Aes128Key& aes_iv,
    Callbacks callbacks)
    : io_thread_(io_thread),
      callbacks_(std::move(callbacks)),
      alive_(std::make_shared<std::atomic<bool>>(true)),
      rx_runner_(std::move(rx_runner)) {
  MirrorPacketParser::Callbacks parser_cbs;
  parser_cbs.on_codec_config = [this](const MirrorCodecConfig& cfg) {
    if (callbacks_.on_codec_config) {
      callbacks_.on_codec_config(cfg);
    }
  };
  parser_cbs.on_video_frame = [this](MirrorVideoFrame frame) {
    if (callbacks_.on_video_frame) {
      callbacks_.on_video_frame(std::move(frame));
    }
  };
  parser_cbs.on_video_paused = [this]() {
    if (callbacks_.on_video_paused) {
      callbacks_.on_video_paused();
    }
  };
  parser_cbs.on_video_resumed = [this]() {
    if (callbacks_.on_video_resumed) {
      callbacks_.on_video_resumed();
    }
  };
  parser_ = std::make_unique<MirrorPacketParser>(aes_key, aes_iv,
                                                 std::move(parser_cbs));
}

AirPlayVideoReceiver::~AirPlayVideoReceiver() {
  Stop();
}

status_t AirPlayVideoReceiver::Start(uint16_t preferred_port) {
  if (running_.load(std::memory_order_acquire)) {
    return OK;
  }
  if (io_thread_ == nullptr || rx_runner_ == nullptr) {
    return BAD_VALUE;
  }

  const status_t init_status = parser_->Init();
  if (init_status != OK) {
    return init_status;
  }

  alive_->store(true, std::memory_order_release);

  status_t bind_status = OK;
  uint16_t bound_port = 0;

  io_thread_->Invoke([this, preferred_port, &bind_status, &bound_port]() {
    base::net::Socket* raw_sock =
        io_thread_->socket_server()->CreateSocket(AF_INET, SOCK_STREAM);
    if (raw_sock == nullptr) {
      AVE_LOG(LS_ERROR) << "AirPlayVideoReceiver: failed to create TCP socket";
      bind_status = NO_MEMORY;
      return;
    }

    std::unique_ptr<base::net::Socket> sock(raw_sock);
    const base::net::SocketAddress bind_addr("0.0.0.0", preferred_port);
    if (sock->Bind(bind_addr) < 0) {
      AVE_LOG(LS_ERROR) << "AirPlayVideoReceiver: bind failed on port "
                        << preferred_port << " err=" << sock->GetError();
      bind_status = UNKNOWN_ERROR;
      return;
    }
    if (sock->Listen(kVideoListenBacklog) < 0) {
      AVE_LOG(LS_ERROR) << "AirPlayVideoReceiver: listen failed err="
                        << sock->GetError();
      bind_status = UNKNOWN_ERROR;
      return;
    }

    bound_port = sock->GetLocalAddress().port();
    sock->SignalReadEvent.connect(this,
                                  &AirPlayVideoReceiver::OnListenReadEvent);
    listen_socket_ = std::move(sock);
  });

  if (bind_status != OK) {
    return bind_status;
  }

  local_port_ = bound_port;
  running_.store(true, std::memory_order_release);
  AVE_LOG(LS_INFO) << "AirPlayVideoReceiver listening on TCP port "
                   << local_port_;
  return OK;
}

void AirPlayVideoReceiver::Stop() {
  alive_->store(false, std::memory_order_release);
  const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
  if (!was_running && listen_socket_ == nullptr && client_socket_ == nullptr) {
    return;
  }

  if (io_thread_ != nullptr) {
    io_thread_->Invoke([this]() {
      if (client_socket_) {
        client_socket_->SignalReadPacket.disconnect(this);
        client_socket_->SignalClose.disconnect(this);
        client_socket_->Close();
        client_socket_.reset();
      }
      if (listen_socket_) {
        listen_socket_->SignalReadEvent.disconnect(this);
        listen_socket_->Close();
        listen_socket_.reset();
      }
    });
  }

  // Drain pending parser tasks on rx_runner_ by destroying/recreating or
  // waiting via a barrier? rx_runner_ is owned by us, so resetting it joins
  // its task queue cleanly after alive_ == false.
  local_port_ = 0;
}

status_t AirPlayVideoReceiver::FeedRawBytes(const uint8_t* data, size_t size) {
  if (parser_ == nullptr) {
    return INVALID_OPERATION;
  }
  return parser_->Feed(data, size);
}

void AirPlayVideoReceiver::OnListenReadEvent(base::net::Socket* socket) {
  if (socket == nullptr || socket != listen_socket_.get()) {
    return;
  }

  while (true) {
    base::net::SocketAddress remote_addr;
    base::net::Socket* accepted = socket->Accept(&remote_addr);
    if (accepted == nullptr) {
      break;
    }

    (void)accepted->SetOption(base::net::Socket::OPT_NODELAY, 1);
    (void)accepted->SetOption(base::net::Socket::OPT_RCVBUF,
                              kVideoRecvBufBytes);

    if (client_socket_) {
      AVE_LOG(LS_INFO)
          << "AirPlayVideoReceiver replacing existing client connection with "
          << remote_addr.ToString();
      client_socket_->SignalReadPacket.disconnect(this);
      client_socket_->SignalClose.disconnect(this);
      client_socket_->Close();
      client_socket_.reset();

      auto alive = alive_;
      rx_runner_->PostTask([this, alive]() {
        if (!alive->load(std::memory_order_acquire)) {
          return;
        }
        parser_->Reset();
      });
    } else {
      AVE_LOG(LS_INFO) << "AirPlayVideoReceiver accepted mirror client from "
                       << remote_addr.ToString();
    }

    client_socket_ = std::make_unique<base::net::AsyncTCPSocket>(accepted);
    client_socket_->SignalReadPacket.connect(
        this, &AirPlayVideoReceiver::OnClientReadPacket);
    client_socket_->SignalClose.connect(this,
                                        &AirPlayVideoReceiver::OnClientClose);
  }
}

void AirPlayVideoReceiver::OnClientReadPacket(
    base::net::AsyncPacketSocket* socket,
    const uint8_t* data,
    size_t size,
    const base::net::SocketAddress& /*remote_addr*/,
    int64_t /*packet_time_us*/) {
  if (socket != client_socket_.get() || data == nullptr || size == 0) {
    return;
  }
  if (!alive_->load(std::memory_order_acquire)) {
    return;
  }

  std::vector<uint8_t> chunk(data, data + size);
  auto alive = alive_;
  rx_runner_->PostTask([this, alive, bytes = std::move(chunk)]() {
    if (!alive->load(std::memory_order_acquire)) {
      return;
    }
    const status_t status = parser_->Feed(bytes.data(), bytes.size());
    if (status != OK) {
      AVE_LOG(LS_ERROR) << "AirPlayVideoReceiver parser error: " << status;
    }
  });
}

void AirPlayVideoReceiver::OnClientClose(base::net::AsyncPacketSocket* socket,
                                         int32_t error) {
  AVE_LOG(LS_INFO) << "AirPlayVideoReceiver client closed (err=" << error
                   << ")";
  auto alive = alive_;
  // Defer socket destruction out of AsyncTCPSocket::OnReadEvent.
  io_thread_->PostTask([this, alive, socket]() {
    if (!alive->load(std::memory_order_acquire)) {
      return;
    }
    CloseClientSocketOnIoThread(socket);
  });

  rx_runner_->PostTask([this, alive]() {
    if (!alive->load(std::memory_order_acquire)) {
      return;
    }
    if (callbacks_.on_disconnected) {
      callbacks_.on_disconnected();
    }
  });
}

void AirPlayVideoReceiver::CloseClientSocketOnIoThread(
    base::net::AsyncPacketSocket* expected) {
  if (client_socket_ && client_socket_.get() == expected) {
    client_socket_->SignalReadPacket.disconnect(this);
    client_socket_->SignalClose.disconnect(this);
    client_socket_->Close();
    client_socket_.reset();
  }
}

}  // namespace airplay
}  // namespace cast
}  // namespace ave
