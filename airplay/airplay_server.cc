/*
 * airplay_server.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/airplay/airplay_server.h"

#include <sys/socket.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <sstream>
#include <utility>

#include "base/logging.h"

namespace ave {
namespace cast {
namespace airplay {

namespace {

constexpr int32_t kServerListenBacklog = 8;
constexpr size_t kMaxHeaderBytes = 64 * 1024;
constexpr size_t kMaxBodyBytes = 4 * 1024 * 1024;

std::string ToLowerAscii(const std::string& input) {
  std::string out = input;
  std::ranges::transform(out, out.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return out;
}

std::string TrimAscii(const std::string& input) {
  size_t start = 0;
  while (start < input.size() &&
         std::isspace(static_cast<unsigned char>(input[start])) != 0) {
    ++start;
  }
  size_t end = input.size();
  while (end > start &&
         std::isspace(static_cast<unsigned char>(input[end - 1])) != 0) {
    --end;
  }
  return input.substr(start, end - start);
}

bool ParseRequestHeaderBlock(const std::string& header_block,
                             AirPlayRequest* req_out,
                             size_t* content_length_out) {
  std::istringstream iss(header_block);
  std::string line;
  if (!std::getline(iss, line)) {
    return false;
  }
  if (!line.empty() && line.back() == '\r') {
    line.pop_back();
  }

  std::istringstream first_line(line);
  if (!(first_line >> req_out->method >> req_out->url >> req_out->protocol)) {
    return false;
  }

  *content_length_out = 0;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty()) {
      break;
    }
    const size_t colon = line.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    const std::string key = ToLowerAscii(TrimAscii(line.substr(0, colon)));
    const std::string val = TrimAscii(line.substr(colon + 1));
    req_out->headers[key] = val;
    if (key == "content-length") {
      try {
        *content_length_out = static_cast<size_t>(std::stoull(val));
      } catch (...) {
        return false;
      }
    }
  }
  return true;
}

}  // namespace

std::string AirPlayRequest::GetHeader(const std::string& name) const {
  const auto it = headers.find(ToLowerAscii(name));
  return it != headers.end() ? it->second : std::string();
}

void AirPlayResponse::SetHeader(const std::string& name,
                                const std::string& value) {
  const std::string lower = ToLowerAscii(name);
  for (auto& kv : headers) {
    if (ToLowerAscii(kv.first) == lower) {
      kv.second = value;
      return;
    }
  }
  headers.emplace_back(name, value);
}

std::vector<uint8_t> AirPlayResponse::Serialize() const {
  std::ostringstream oss;
  oss << (protocol.empty() ? "RTSP/1.0" : protocol) << ' ' << status_code << ' '
      << (reason.empty() ? "OK" : reason) << "\r\n";

  bool has_content_length = false;
  for (const auto& kv : headers) {
    if (ToLowerAscii(kv.first) == "content-length") {
      has_content_length = true;
    }
    oss << kv.first << ": " << kv.second << "\r\n";
  }
  if (!has_content_length) {
    oss << "Content-Length: " << body.size() << "\r\n";
  }
  oss << "\r\n";

  const std::string head = oss.str();
  std::vector<uint8_t> out;
  out.reserve(head.size() + body.size());
  out.insert(out.end(), head.begin(), head.end());
  out.insert(out.end(), body.begin(), body.end());
  return out;
}

AirPlayServer::AirPlayServer(base::net::SocketThread* io_thread,
                             base::TaskRunner* control_runner,
                             Callbacks callbacks)
    : io_thread_(io_thread),
      control_runner_(control_runner),
      callbacks_(std::move(callbacks)),
      alive_(std::make_shared<std::atomic<bool>>(true)) {}

AirPlayServer::~AirPlayServer() {
  Stop();
}

status_t AirPlayServer::Start(uint16_t port) {
  if (running_.load(std::memory_order_acquire)) {
    return OK;
  }
  if (io_thread_ == nullptr || control_runner_ == nullptr) {
    return BAD_VALUE;
  }

  alive_->store(true, std::memory_order_release);

  status_t status = OK;
  uint16_t bound_port = 0;

  io_thread_->Invoke([this, port, &status, &bound_port]() {
    base::net::Socket* raw_sock =
        io_thread_->socket_server()->CreateSocket(AF_INET, SOCK_STREAM);
    if (raw_sock == nullptr) {
      status = NO_MEMORY;
      return;
    }

    std::unique_ptr<base::net::Socket> sock(raw_sock);
    const base::net::SocketAddress bind_addr("0.0.0.0", port);
    if (sock->Bind(bind_addr) < 0) {
      AVE_LOG(LS_ERROR) << "AirPlayServer: bind failed on port " << port
                        << " err=" << sock->GetError();
      status = UNKNOWN_ERROR;
      return;
    }
    if (sock->Listen(kServerListenBacklog) < 0) {
      AVE_LOG(LS_ERROR) << "AirPlayServer: listen failed err="
                        << sock->GetError();
      status = UNKNOWN_ERROR;
      return;
    }

    bound_port = sock->GetLocalAddress().port();
    sock->SignalReadEvent.connect(this, &AirPlayServer::OnListenReadEvent);
    listen_socket_ = std::move(sock);
  });

  if (status != OK) {
    return status;
  }

  local_port_ = bound_port;
  running_.store(true, std::memory_order_release);
  AVE_LOG(LS_INFO) << "AirPlayServer listening on TCP port " << local_port_;
  return OK;
}

void AirPlayServer::Stop() {
  alive_->store(false, std::memory_order_release);
  const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
  if (!was_running && listen_socket_ == nullptr && connections_.empty()) {
    return;
  }

  if (io_thread_ != nullptr) {
    io_thread_->Invoke([this]() {
      for (auto& kv : connections_) {
        if (kv.second && kv.second->socket) {
          kv.second->socket->SignalReadPacket.disconnect(this);
          kv.second->socket->SignalClose.disconnect(this);
          kv.second->socket->Close();
        }
      }
      connections_.clear();
      socket_to_id_.clear();

      if (listen_socket_) {
        listen_socket_->SignalReadEvent.disconnect(this);
        listen_socket_->Close();
        listen_socket_.reset();
      }
    });
  }
  local_port_ = 0;
}

void AirPlayServer::SendResponse(uint64_t conn_id, AirPlayResponse response) {
  if (!running_.load(std::memory_order_acquire) || io_thread_ == nullptr) {
    return;
  }
  std::vector<uint8_t> raw = response.Serialize();
  const bool close_after = response.close_connection;
  auto alive = alive_;
  io_thread_->PostTask(
      [this, alive, conn_id, bytes = std::move(raw), close_after]() {
        if (!alive->load(std::memory_order_acquire)) {
          return;
        }
        const auto it = connections_.find(conn_id);
        if (it == connections_.end() || !it->second || !it->second->socket) {
          return;
        }
        (void)it->second->socket->Send(bytes.data(), bytes.size());
        if (close_after) {
          RemoveConnectionOnIoThread(conn_id);
        }
      });
}

void AirPlayServer::CloseConnection(uint64_t conn_id) {
  if (io_thread_ == nullptr) {
    return;
  }
  auto alive = alive_;
  io_thread_->PostTask([this, alive, conn_id]() {
    if (!alive->load(std::memory_order_acquire)) {
      return;
    }
    RemoveConnectionOnIoThread(conn_id);
  });
}

void AirPlayServer::OnListenReadEvent(base::net::Socket* socket) {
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

    auto conn = std::make_unique<Connection>();
    conn->id = next_conn_id_++;
    conn->remote_addr = remote_addr;
    conn->socket = std::make_unique<base::net::AsyncTCPSocket>(accepted);
    conn->socket->SignalReadPacket.connect(this,
                                           &AirPlayServer::OnClientReadPacket);
    conn->socket->SignalClose.connect(this, &AirPlayServer::OnClientClose);

    const uint64_t conn_id = conn->id;
    socket_to_id_[conn->socket.get()] = conn_id;
    connections_[conn_id] = std::move(conn);

    AVE_LOG(LS_INFO) << "AirPlayServer accepted connection #" << conn_id
                     << " from " << remote_addr.ToString();

    auto alive = alive_;
    control_runner_->PostTask([this, alive, conn_id, remote_addr]() {
      if (!alive->load(std::memory_order_acquire)) {
        return;
      }
      if (callbacks_.on_connected) {
        callbacks_.on_connected(conn_id, remote_addr);
      }
    });
  }
}

void AirPlayServer::OnClientReadPacket(
    base::net::AsyncPacketSocket* socket,
    const uint8_t* data,
    size_t size,
    const base::net::SocketAddress& /*remote_addr*/,
    int64_t /*packet_time_us*/) {
  if (!alive_->load(std::memory_order_acquire) || data == nullptr ||
      size == 0) {
    return;
  }
  const auto id_it = socket_to_id_.find(socket);
  if (id_it == socket_to_id_.end()) {
    return;
  }
  const auto conn_it = connections_.find(id_it->second);
  if (conn_it == connections_.end() || !conn_it->second) {
    return;
  }

  Connection* conn = conn_it->second.get();
  conn->rx_buffer.insert(conn->rx_buffer.end(), data, data + size);
  DrainConnectionRequestsOnIoThread(conn);
}

void AirPlayServer::DrainConnectionRequestsOnIoThread(Connection* conn) {
  constexpr std::array<char, 4> kHeaderTerminator = {'\r', '\n', '\r', '\n'};

  while (!conn->rx_buffer.empty()) {
    const auto found = std::ranges::search(conn->rx_buffer, kHeaderTerminator);
    if (found.empty()) {
      if (conn->rx_buffer.size() > kMaxHeaderBytes) {
        AVE_LOG(LS_ERROR) << "AirPlayServer header exceeds limit on conn #"
                          << conn->id;
        const uint64_t conn_id = conn->id;
        auto alive = alive_;
        io_thread_->PostTask([this, alive, conn_id]() {
          if (alive->load(std::memory_order_acquire)) {
            RemoveConnectionOnIoThread(conn_id);
          }
        });
      }
      return;
    }

    const auto header_end = static_cast<size_t>(
        std::distance(conn->rx_buffer.begin(), found.begin()));
    const std::string header_block(
        reinterpret_cast<const char*>(conn->rx_buffer.data()), header_end);

    AirPlayRequest req;
    size_t content_length = 0;
    if (!ParseRequestHeaderBlock(header_block, &req, &content_length) ||
        content_length > kMaxBodyBytes) {
      AVE_LOG(LS_ERROR) << "AirPlayServer malformed request on conn #"
                        << conn->id;
      const uint64_t conn_id = conn->id;
      auto alive = alive_;
      io_thread_->PostTask([this, alive, conn_id]() {
        if (alive->load(std::memory_order_acquire)) {
          RemoveConnectionOnIoThread(conn_id);
        }
      });
      return;
    }

    const size_t total_len = header_end + 4 + content_length;
    if (conn->rx_buffer.size() < total_len) {
      return;  // Wait for remaining body bytes.
    }

    if (content_length > 0) {
      req.body.assign(
          conn->rx_buffer.begin() + static_cast<std::ptrdiff_t>(header_end + 4),
          conn->rx_buffer.begin() + static_cast<std::ptrdiff_t>(total_len));
    }

    conn->rx_buffer.erase(
        conn->rx_buffer.begin(),
        conn->rx_buffer.begin() + static_cast<std::ptrdiff_t>(total_len));

    const uint64_t conn_id = conn->id;
    const base::net::SocketAddress remote_addr = conn->remote_addr;
    auto alive = alive_;
    control_runner_->PostTask([this, alive, conn_id, remote_addr,
                               request = std::move(req)]() mutable {
      if (!alive->load(std::memory_order_acquire)) {
        return;
      }
      if (callbacks_.on_request) {
        callbacks_.on_request(conn_id, remote_addr, std::move(request));
      }
    });
  }
}

void AirPlayServer::OnClientClose(base::net::AsyncPacketSocket* socket,
                                  int32_t error) {
  const auto id_it = socket_to_id_.find(socket);
  if (id_it == socket_to_id_.end()) {
    return;
  }
  const uint64_t conn_id = id_it->second;
  AVE_LOG(LS_INFO) << "AirPlayServer connection #" << conn_id
                   << " closed (err=" << error << ")";

  auto alive = alive_;
  // Defer socket teardown out of AsyncTCPSocket::OnReadEvent.
  io_thread_->PostTask([this, alive, conn_id]() {
    if (!alive->load(std::memory_order_acquire)) {
      return;
    }
    RemoveConnectionOnIoThread(conn_id);
  });

  control_runner_->PostTask([this, alive, conn_id]() {
    if (!alive->load(std::memory_order_acquire)) {
      return;
    }
    if (callbacks_.on_disconnected) {
      callbacks_.on_disconnected(conn_id);
    }
  });
}

void AirPlayServer::RemoveConnectionOnIoThread(uint64_t conn_id) {
  const auto it = connections_.find(conn_id);
  if (it == connections_.end()) {
    return;
  }
  if (it->second && it->second->socket) {
    socket_to_id_.erase(it->second->socket.get());
    it->second->socket->SignalReadPacket.disconnect(this);
    it->second->socket->SignalClose.disconnect(this);
    it->second->socket->Close();
  }
  connections_.erase(it);
}

}  // namespace airplay
}  // namespace cast
}  // namespace ave
