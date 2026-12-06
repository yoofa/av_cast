/*
 * airplay_server.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_AIRPLAY_AIRPLAY_SERVER_H_
#define AV_CAST_AIRPLAY_AIRPLAY_SERVER_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/errors.h"
#include "base/net/async_tcp_socket.h"
#include "base/net/socket.h"
#include "base/net/socket_address.h"
#include "base/net/socket_thread.h"
#include "base/task_util/task_runner.h"
#include "base/third_party/sigslot/sigslot.h"

namespace ave {
namespace cast {
namespace airplay {

struct AirPlayRequest {
  std::string method;
  std::string url;
  std::string protocol = "RTSP/1.0";
  // Lowercase header keys -> header values.
  std::map<std::string, std::string> headers;
  std::vector<uint8_t> body;

  std::string GetHeader(const std::string& name) const;
};

struct AirPlayResponse {
  std::string protocol = "RTSP/1.0";
  int status_code = 200;
  std::string reason = "OK";
  std::vector<std::pair<std::string, std::string>> headers;
  std::vector<uint8_t> body;
  bool close_connection = false;

  void SetHeader(const std::string& name, const std::string& value);
  std::vector<uint8_t> Serialize() const;
};

// Non-blocking RTSP/1.0 & HTTP/1.1 TCP server for AirPlay/RAOP control.
// All socket accept/read/write happens on the shared SocketThread (io_thread),
// and complete parsed requests are dispatched onto control_runner_.
class AirPlayServer : public sigslot::has_slots<> {
 public:
  struct Callbacks {
    std::function<void(uint64_t conn_id,
                       const base::net::SocketAddress& remote_addr)>
        on_connected;
    std::function<void(uint64_t conn_id,
                       const base::net::SocketAddress& remote_addr,
                       AirPlayRequest request)>
        on_request;
    std::function<void(uint64_t conn_id)> on_disconnected;
  };

  AirPlayServer(base::net::SocketThread* io_thread,
                base::TaskRunner* control_runner,
                Callbacks callbacks);
  ~AirPlayServer() override;

  AirPlayServer(const AirPlayServer&) = delete;
  AirPlayServer& operator=(const AirPlayServer&) = delete;

  status_t Start(uint16_t port);
  void Stop();

  void SendResponse(uint64_t conn_id, AirPlayResponse response);
  void CloseConnection(uint64_t conn_id);

  uint16_t local_port() const { return local_port_; }
  bool is_running() const { return running_.load(std::memory_order_acquire); }

 private:
  struct Connection {
    uint64_t id = 0;
    base::net::SocketAddress remote_addr;
    std::unique_ptr<base::net::AsyncTCPSocket> socket;
    std::vector<uint8_t> rx_buffer;
  };

  // All methods below run on io_thread_.
  void OnListenReadEvent(base::net::Socket* socket);
  void OnClientReadPacket(base::net::AsyncPacketSocket* socket,
                          const uint8_t* data,
                          size_t size,
                          const base::net::SocketAddress& remote_addr,
                          int64_t packet_time_us);
  void OnClientClose(base::net::AsyncPacketSocket* socket, int32_t error);
  void DrainConnectionRequestsOnIoThread(Connection* conn);
  void RemoveConnectionOnIoThread(uint64_t conn_id);

  base::net::SocketThread* io_thread_;
  base::TaskRunner* control_runner_;
  Callbacks callbacks_;

  // Owned and mutated exclusively on io_thread_.
  std::unique_ptr<base::net::Socket> listen_socket_;
  std::map<uint64_t, std::unique_ptr<Connection>> connections_;
  std::map<base::net::AsyncPacketSocket*, uint64_t> socket_to_id_;
  uint64_t next_conn_id_ = 1;

  uint16_t local_port_ = 0;
  std::atomic<bool> running_{false};
  std::shared_ptr<std::atomic<bool>> alive_;
};

}  // namespace airplay
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_AIRPLAY_AIRPLAY_SERVER_H_
