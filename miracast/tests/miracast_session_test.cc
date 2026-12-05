/*
 * miracast_session_test.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/miracast/miracast_session.h"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "av_cast/miracast/miracast_sink.h"
#include "av_cast/miracast/rtsp_message.h"
#include "base/net/socket_thread.h"
#include "base/net/wifi_p2p/wifi_p2p_manager.h"
#include "base/task_util/task_runner.h"

namespace ave {
namespace cast {
namespace miracast {
namespace {

// Deterministic in-memory RtspTransport that records all Sink->Source bytes
// and allows tests to inject Source->Sink RTSP messages (optionally
// fragmented).
class FakeRtspTransport final : public RtspTransport {
 public:
  explicit FakeRtspTransport(base::TaskRunner* callback_runner,
                             bool fail_connect = false)
      : callback_runner_(callback_runner), fail_connect_(fail_connect) {}

  void SetListener(Listener* listener) override { listener_ = listener; }

  status_t Connect(const std::string& host, uint16_t port) override {
    {
      std::scoped_lock lock(mu_);
      connected_host_ = host;
      connected_port_ = port;
      ++connect_calls_;
    }
    if (fail_connect_) {
      callback_runner_->PostTask([this]() {
        if (listener_) {
          listener_->OnClosed(FAILED_TRANSACTION);
        }
      });
      return OK;
    }
    callback_runner_->PostTask([this]() {
      if (listener_) {
        listener_->OnConnected();
      }
    });
    return OK;
  }

  status_t Send(const uint8_t* data, size_t size) override {
    std::scoped_lock lock(mu_);
    std::vector<RtspMessage> parsed;
    EXPECT_EQ(outgoing_framer_.Feed(data, size, &parsed), OK);
    for (auto& m : parsed) {
      sent_messages_.push_back(std::move(m));
    }
    cv_.notify_all();
    return OK;
  }

  void Close() override {
    std::scoped_lock lock(mu_);
    closed_ = true;
    cv_.notify_all();
  }

  // Test helpers (callable from test thread).
  void InjectFromSource(const std::string& raw, bool byte_by_byte = false) {
    callback_runner_->PostTaskAndWait([this, raw, byte_by_byte]() {
      if (!listener_) {
        return;
      }
      if (byte_by_byte) {
        for (char c : raw) {
          const auto b = static_cast<uint8_t>(c);
          listener_->OnDataReceived(&b, 1);
        }
      } else {
        listener_->OnDataReceived(reinterpret_cast<const uint8_t*>(raw.data()),
                                  raw.size());
      }
    });
  }

  bool WaitForSentCount(size_t count, int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                        [&]() { return sent_messages_.size() >= count; });
  }

  RtspMessage GetSent(size_t idx) {
    std::scoped_lock lock(mu_);
    return sent_messages_.at(idx);
  }

  size_t SentCount() {
    std::scoped_lock lock(mu_);
    return sent_messages_.size();
  }

 private:
  base::TaskRunner* callback_runner_ = nullptr;
  bool fail_connect_ = false;
  Listener* listener_ = nullptr;

  std::mutex mu_;
  std::condition_variable cv_;
  std::string connected_host_;
  uint16_t connected_port_ = 0;
  int connect_calls_ = 0;
  bool closed_ = false;
  RtspMessageFramer outgoing_framer_;
  std::vector<RtspMessage> sent_messages_;
};

class RecordingSessionListener final : public MiracastSession::Listener {
 public:
  void OnSessionStateChanged(MiracastSessionState state) override {
    std::scoped_lock lock(mu_);
    states_.push_back(state);
    cv_.notify_all();
  }

  void OnParametersNegotiated(const WfdSessionParameters& params) override {
    std::scoped_lock lock(mu_);
    negotiated_params_ = params;
    has_params_ = true;
    cv_.notify_all();
  }

  void OnTransportNegotiated(const WfdTransportInfo& transport) override {
    std::scoped_lock lock(mu_);
    transport_ = transport;
    has_transport_ = true;
    cv_.notify_all();
  }

  void OnStandbyRequested() override {
    std::scoped_lock lock(mu_);
    standby_count_++;
    cv_.notify_all();
  }

  void OnSessionError(status_t error, const std::string& detail) override {
    std::scoped_lock lock(mu_);
    last_error_ = error;
    last_error_detail_ = detail;
    error_count_++;
    cv_.notify_all();
  }

  void OnSessionClosed() override {
    std::scoped_lock lock(mu_);
    closed_count_++;
    cv_.notify_all();
  }

  bool WaitForState(MiracastSessionState target, int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&]() {
      for (auto s : states_) {
        if (s == target) {
          return true;
        }
      }
      return false;
    });
  }

  bool WaitForError(int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                        [&]() { return error_count_ > 0; });
  }

  bool WaitForClosed(int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                        [&]() { return closed_count_ > 0; });
  }

  std::mutex mu_;
  std::condition_variable cv_;
  std::vector<MiracastSessionState> states_;
  bool has_params_ = false;
  WfdSessionParameters negotiated_params_;
  bool has_transport_ = false;
  WfdTransportInfo transport_;
  int standby_count_ = 0;
  status_t last_error_ = OK;
  std::string last_error_detail_;
  int error_count_ = 0;
  int closed_count_ = 0;
};

TEST(MiracastSessionTest, FullWfdNegotiationKeepAliveIdrAndTeardown) {
  FakeRtspTransport* raw_transport = nullptr;
  MiracastSessionConfig cfg;
  cfg.capabilities = WfdCapabilities::CreateDefaultSink(19123, 0);
  cfg.min_idr_interval_ms = 200;
  cfg.transport_factory = [&](base::net::SocketThread* /*io*/,
                              base::TaskRunner* cb_runner) {
    auto ptr = std::make_unique<FakeRtspTransport>(cb_runner);
    raw_transport = ptr.get();
    return ptr;
  };

  MiracastSession session(cfg);
  RecordingSessionListener listener;
  session.SetListener(&listener);

  ASSERT_EQ(session.Start("192.168.49.1", 7236), OK);
  ASSERT_TRUE(listener.WaitForState(MiracastSessionState::kConnected));
  ASSERT_NE(raw_transport, nullptr);

  // --- M1: Source -> Sink OPTIONS * (delivered byte-by-byte!) ---
  RtspMessage m1 = RtspMessage::MakeRequest("OPTIONS", "*", 1);
  m1.SetHeader("Require", "org.wfa.wfd1.0");
  raw_transport->InjectFromSource(m1.Serialize(), /*byte_by_byte=*/true);

  // Sink should reply M1 200 OK AND immediately send M2 OPTIONS *.
  ASSERT_TRUE(raw_transport->WaitForSentCount(2));
  {
    auto m1_resp = raw_transport->GetSent(0);
    EXPECT_TRUE(m1_resp.IsResponse());
    EXPECT_EQ(m1_resp.status_code, 200);
    EXPECT_EQ(m1_resp.GetCSeq(), 1);
    ASSERT_TRUE(m1_resp.GetHeader("Public").has_value());
    EXPECT_NE(m1_resp.GetHeader("Public")->find("org.wfa.wfd1.0"),
              std::string::npos);

    auto m2_req = raw_transport->GetSent(1);
    EXPECT_TRUE(m2_req.IsRequest());
    EXPECT_EQ(m2_req.method, "OPTIONS");
    EXPECT_EQ(m2_req.GetHeader("Require"), "org.wfa.wfd1.0");
    ASSERT_TRUE(m2_req.GetCSeq().has_value());

    // --- M2 Response from Source ---
    RtspMessage m2_resp =
        RtspMessage::MakeResponse(200, "OK", *m2_req.GetCSeq());
    m2_resp.SetHeader(
        "Public",
        "org.wfa.wfd1.0, GET_PARAMETER, SET_PARAMETER, SETUP, PLAY, PAUSE, "
        "TEARDOWN");
    raw_transport->InjectFromSource(m2_resp.Serialize());
  }

  // --- M3: Source -> Sink GET_PARAMETER ---
  RtspMessage m3 =
      RtspMessage::MakeRequest("GET_PARAMETER", "rtsp://localhost/wfd1.0", 2);
  m3.SetHeader("Content-Type", "text/parameters");
  m3.body =
      "wfd_video_formats\r\n"
      "wfd_audio_codecs\r\n"
      "wfd_client_rtp_ports\r\n"
      "wfd_content_protection\r\n";
  raw_transport->InjectFromSource(m3.Serialize());

  ASSERT_TRUE(raw_transport->WaitForSentCount(3));
  {
    auto m3_resp = raw_transport->GetSent(2);
    EXPECT_TRUE(m3_resp.IsResponse());
    EXPECT_EQ(m3_resp.status_code, 200);
    EXPECT_EQ(m3_resp.GetCSeq(), 2);
    EXPECT_NE(m3_resp.body.find("wfd_client_rtp_ports: RTP/AVP/UDP;unicast "
                                "19123 0 mode=play"),
              std::string::npos);
    EXPECT_NE(m3_resp.body.find("wfd_video_formats:"), std::string::npos);
    EXPECT_NE(m3_resp.body.find("wfd_audio_codecs:"), std::string::npos);
  }

  // --- M4: Source -> Sink SET_PARAMETER ---
  RtspMessage m4 =
      RtspMessage::MakeRequest("SET_PARAMETER", "rtsp://localhost/wfd1.0", 3);
  m4.SetHeader("Content-Type", "text/parameters");
  m4.body =
      "wfd_video_formats: 38 00 02 08 00000040 00000000 00000000 00 0000 0000 "
      "00 none none\r\n"
      "wfd_audio_codecs: LPCM 00000002 00\r\n"
      "wfd_presentation_URL: rtsp://192.168.49.1/wfd1.0/streamid=0 none\r\n"
      "wfd_client_rtp_ports: RTP/AVP/UDP;unicast 19123 0 mode=play\r\n";
  raw_transport->InjectFromSource(m4.Serialize());

  ASSERT_TRUE(raw_transport->WaitForSentCount(4));
  EXPECT_EQ(raw_transport->GetSent(3).status_code, 200);
  {
    auto params = session.GetNegotiatedParameters();
    ASSERT_TRUE(params.video.has_value());
    EXPECT_EQ(params.video->mode.width, 1280);
    EXPECT_EQ(params.video->mode.height, 720);
    EXPECT_EQ(params.video->mode.fps, 60);
    ASSERT_TRUE(params.audio.has_value());
    EXPECT_EQ(params.audio->codec, WfdAudioCodec::kLpcm);
    EXPECT_EQ(params.audio->sample_rate, 48000);
  }

  // --- M5: Source -> Sink SET_PARAMETER trigger SETUP ---
  RtspMessage m5 =
      RtspMessage::MakeRequest("SET_PARAMETER", "rtsp://localhost/wfd1.0", 4);
  m5.SetHeader("Content-Type", "text/parameters");
  m5.body = "wfd_trigger_method: SETUP\r\n";
  raw_transport->InjectFromSource(m5.Serialize());

  // Sink replies M5 200 OK and sends M6 SETUP.
  ASSERT_TRUE(raw_transport->WaitForSentCount(6));
  EXPECT_EQ(raw_transport->GetSent(4).status_code, 200);
  auto m6_req = raw_transport->GetSent(5);
  EXPECT_EQ(m6_req.method, "SETUP");
  EXPECT_EQ(m6_req.uri, "rtsp://192.168.49.1/wfd1.0/streamid=0");
  EXPECT_EQ(m6_req.GetHeader("Transport"),
            "RTP/AVP/UDP;unicast;client_port=19123");

  // --- M6 Response from Source ---
  RtspMessage m6_resp = RtspMessage::MakeResponse(200, "OK", *m6_req.GetCSeq());
  m6_resp.SetHeader("Session", "WFD_SESS_42;timeout=30");
  m6_resp.SetHeader("Transport",
                    "RTP/AVP/UDP;unicast;client_port=19123;server_port=15550");
  raw_transport->InjectFromSource(m6_resp.Serialize());

  // Sink transitions to kSetup and automatically sends M7 PLAY.
  ASSERT_TRUE(raw_transport->WaitForSentCount(7));
  auto m7_req = raw_transport->GetSent(6);
  EXPECT_EQ(m7_req.method, "PLAY");
  EXPECT_EQ(m7_req.GetHeader("Session"), "WFD_SESS_42");
  EXPECT_EQ(session.GetTransportInfo().server_rtp_port, 15550);

  // --- M7 Response from Source -> Playing ---
  RtspMessage m7_resp = RtspMessage::MakeResponse(200, "OK", *m7_req.GetCSeq());
  raw_transport->InjectFromSource(m7_resp.Serialize());
  ASSERT_TRUE(listener.WaitForState(MiracastSessionState::kPlaying));
  EXPECT_EQ(session.GetSessionId(), "WFD_SESS_42");

  // --- M16 Keep-Alive (empty GET_PARAMETER) ---
  RtspMessage m16 =
      RtspMessage::MakeRequest("GET_PARAMETER", "rtsp://localhost/wfd1.0", 5);
  m16.SetHeader("Session", "WFD_SESS_42");
  raw_transport->InjectFromSource(m16.Serialize());

  ASSERT_TRUE(raw_transport->WaitForSentCount(8));
  EXPECT_EQ(raw_transport->GetSent(7).status_code, 200);
  EXPECT_EQ(raw_transport->GetSent(7).GetCSeq(), 5);

  // --- M13 IDR Request (with rate limiting) ---
  EXPECT_EQ(session.RequestIdr(), OK);
  EXPECT_EQ(session.RequestIdr(),
            OK);  // Rate-limited (min_idr_interval_ms=200)
  ASSERT_TRUE(raw_transport->WaitForSentCount(9));
  auto m13_req = raw_transport->GetSent(8);
  EXPECT_EQ(m13_req.method, "SET_PARAMETER");
  EXPECT_EQ(m13_req.GetHeader("Session"), "WFD_SESS_42");
  EXPECT_EQ(m13_req.body, "wfd_idr_request\r\n");

  RtspMessage m13_resp =
      RtspMessage::MakeResponse(200, "OK", *m13_req.GetCSeq());
  raw_transport->InjectFromSource(m13_resp.Serialize());

  // --- M8 Teardown ---
  EXPECT_EQ(session.Teardown(), OK);
  ASSERT_TRUE(raw_transport->WaitForSentCount(10));
  auto m8_req = raw_transport->GetSent(9);
  EXPECT_EQ(m8_req.method, "TEARDOWN");
  EXPECT_EQ(m8_req.GetHeader("Session"), "WFD_SESS_42");

  RtspMessage m8_resp = RtspMessage::MakeResponse(200, "OK", *m8_req.GetCSeq());
  raw_transport->InjectFromSource(m8_resp.Serialize());

  ASSERT_TRUE(listener.WaitForClosed());
  EXPECT_EQ(session.GetState(), MiracastSessionState::kStopped);

  session.Stop();
}

TEST(MiracastSessionTest, ConnectRetrySucceedsOnSecondAttempt) {
  std::atomic<int> attempts{0};
  MiracastSessionConfig cfg;
  cfg.connect_retry_interval_ms = 20;
  cfg.connect_max_retries = 3;
  cfg.transport_factory = [&](base::net::SocketThread* /*io*/,
                              base::TaskRunner* cb_runner) {
    int n = ++attempts;
    return std::make_unique<FakeRtspTransport>(cb_runner,
                                               /*fail_connect=*/(n == 1));
  };

  MiracastSession session(cfg);
  RecordingSessionListener listener;
  session.SetListener(&listener);

  ASSERT_EQ(session.Start("192.168.49.1", 7236), OK);
  ASSERT_TRUE(listener.WaitForState(MiracastSessionState::kConnected));
  EXPECT_EQ(attempts.load(), 2);

  session.Stop();
}

TEST(MiracastSessionTest, KeepAliveTimeoutTriggersError) {
  FakeRtspTransport* raw_transport = nullptr;
  MiracastSessionConfig cfg;
  cfg.keepalive_timeout_ms = 80;
  cfg.watchdog_interval_ms = 25;
  cfg.transport_factory = [&](base::net::SocketThread* /*io*/,
                              base::TaskRunner* cb_runner) {
    auto ptr = std::make_unique<FakeRtspTransport>(cb_runner);
    raw_transport = ptr.get();
    return ptr;
  };

  MiracastSession session(cfg);
  RecordingSessionListener listener;
  session.SetListener(&listener);

  ASSERT_EQ(session.Start("192.168.49.1", 7236), OK);
  ASSERT_TRUE(listener.WaitForState(MiracastSessionState::kConnected));

  // Fast-track into kPlaying via M5 SETUP -> M6 -> M7.
  RtspMessage m5 =
      RtspMessage::MakeRequest("SET_PARAMETER", "rtsp://localhost/wfd1.0", 1);
  m5.body = "wfd_trigger_method: SETUP\r\n";
  raw_transport->InjectFromSource(m5.Serialize());

  ASSERT_TRUE(raw_transport->WaitForSentCount(2));
  auto m6_req = raw_transport->GetSent(1);
  RtspMessage m6_resp = RtspMessage::MakeResponse(200, "OK", *m6_req.GetCSeq());
  m6_resp.SetHeader("Session", "S1;timeout=60");
  m6_resp.SetHeader("Transport", "RTP/AVP/UDP;unicast;server_port=15550");
  raw_transport->InjectFromSource(m6_resp.Serialize());

  ASSERT_TRUE(raw_transport->WaitForSentCount(3));
  auto m7_req = raw_transport->GetSent(2);
  raw_transport->InjectFromSource(
      RtspMessage::MakeResponse(200, "OK", *m7_req.GetCSeq()).Serialize());
  ASSERT_TRUE(listener.WaitForState(MiracastSessionState::kPlaying));

  // Do not send M16 keep-alive; watchdog must fire TIMED_OUT.
  ASSERT_TRUE(listener.WaitForError(1500));
  EXPECT_EQ(listener.last_error_, TIMED_OUT);
  EXPECT_EQ(session.GetState(), MiracastSessionState::kError);

  session.Stop();
}

// Fake WifiP2pManager to verify MiracastSink end-to-end orchestration.
class FakeWifiP2pManager final : public base::WifiP2pManager {
 public:
  status_t Initialize() override { return OK; }
  void Shutdown() override {}
  status_t SetDeviceName(const std::string& name) override {
    local_.device_name = name;
    return OK;
  }
  status_t SetWfdSubelements(const std::vector<uint8_t>& data) override {
    local_.wfd_subelements = data;
    return OK;
  }
  std::vector<uint8_t> GetWfdSubelements() const override {
    return local_.wfd_subelements;
  }
  status_t StartDiscovery() override {
    discovering_ = true;
    return OK;
  }
  status_t StopDiscovery() override {
    discovering_ = false;
    return OK;
  }
  status_t StartListen() override {
    listening_ = true;
    return OK;
  }
  status_t StopListen() override {
    listening_ = false;
    return OK;
  }
  status_t Connect(const base::WifiP2pConnectConfig& /*config*/) override {
    return OK;
  }
  status_t AcceptConnection(const std::string& /*peer_address*/,
                            const std::string& /*pin*/) override {
    return OK;
  }
  status_t CancelConnect() override { return OK; }
  status_t Disconnect() override {
    ++disconnect_calls;
    return OK;
  }
  std::vector<base::WifiP2pPeer> GetPeers() const override { return {}; }
  base::WifiP2pLocalDevice GetLocalDevice() const override { return local_; }
  base::WifiP2pState GetState() const override {
    return base::WifiP2pState::kIdle;
  }
  bool IsDiscovering() const override { return discovering_; }
  bool IsListening() const override { return listening_; }
  std::optional<base::WifiP2pGroup> GetCurrentGroup() const override {
    return std::nullopt;
  }
  std::optional<base::WifiP2pConnection> GetCurrentConnection() const override {
    return std::nullopt;
  }
  void SetObserver(base::WifiP2pObserver* observer) override {
    observer_ = observer;
  }

  base::WifiP2pObserver* observer() const { return observer_; }

  base::WifiP2pLocalDevice local_{.device_address = "02:00:00:00:00:01",
                                  .device_name = "FakeSink",
                                  .wfd_subelements = {}};
  bool discovering_ = false;
  bool listening_ = false;
  int disconnect_calls = 0;

 private:
  base::WifiP2pObserver* observer_ = nullptr;
};

class RecordingSinkObserver final : public MiracastObserver {
 public:
  void OnStateChanged(MiracastSinkState state) override {
    std::scoped_lock lock(mu_);
    states_.push_back(state);
    cv_.notify_all();
  }
  void OnPeersChanged(const std::vector<MiracastPeer>& peers) override {
    std::scoped_lock lock(mu_);
    peers_ = peers;
    cv_.notify_all();
  }
  void OnError(status_t error, const std::string& detail) override {
    std::scoped_lock lock(mu_);
    last_error_ = error;
    last_detail_ = detail;
    cv_.notify_all();
  }

  bool WaitForState(MiracastSinkState target, int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&]() {
      for (auto s : states_) {
        if (s == target) {
          return true;
        }
      }
      return false;
    });
  }

  std::mutex mu_;
  std::condition_variable cv_;
  std::vector<MiracastSinkState> states_;
  std::vector<MiracastPeer> peers_;
  status_t last_error_ = OK;
  std::string last_detail_;
};

TEST(MiracastSinkTest, PublishesWfdIeDiscoversSourceAndNegotiatesSession) {
  auto fake_p2p = std::make_unique<FakeWifiP2pManager>();
  FakeWifiP2pManager* p2p_ptr = fake_p2p.get();

  std::mutex rtsp_mu;
  std::condition_variable rtsp_cv;
  FakeRtspTransport* rtsp_ptr = nullptr;
  MiracastConfig cfg;
  cfg.device_name = "Test Miracast Sink";
  cfg.rtp_port = 0;  // Ephemeral UDP port so test never conflicts.
  cfg.session_config.transport_factory = [&](base::net::SocketThread* /*io*/,
                                             base::TaskRunner* cb_runner) {
    auto ptr = std::make_unique<FakeRtspTransport>(cb_runner);
    {
      std::scoped_lock lock(rtsp_mu);
      rtsp_ptr = ptr.get();
    }
    rtsp_cv.notify_all();
    return ptr;
  };

  MiracastSink sink(cfg, std::move(fake_p2p));
  RecordingSinkObserver obs;
  sink.SetObserver(&obs);

  ASSERT_EQ(sink.Initialize(), OK);

  // Verify local WFD Primary Sink subelements were published to WifiP2pManager.
  WfdDeviceInfo published;
  ASSERT_EQ(
      WfdDeviceInfo::ParseSubelements(p2p_ptr->GetWfdSubelements(), &published),
      OK);
  EXPECT_EQ(published.device_type, WfdDeviceType::kPrimarySink);
  EXPECT_TRUE(published.session_available);

  ASSERT_EQ(sink.Start(), OK);
  EXPECT_EQ(sink.GetState(), MiracastSinkState::kDiscovering);

  // Simulate discovering a Miracast Source advertising RTSP port 8236.
  WfdDeviceInfo src_wfd;
  src_wfd.device_type = WfdDeviceType::kSource;
  src_wfd.session_available = true;
  src_wfd.control_port = 8236;

  base::WifiP2pPeer peer;
  peer.device_address = "aa:bb:cc:dd:ee:01";
  peer.device_name = "Android Phone";
  peer.wfd_subelements = src_wfd.SerializeSubelements();
  ASSERT_NE(p2p_ptr->observer(), nullptr);
  p2p_ptr->observer()->OnPeersChanged({peer});

  auto discovered = sink.GetPeers();
  ASSERT_EQ(discovered.size(), 1u);
  EXPECT_TRUE(discovered[0].has_wfd);
  EXPECT_TRUE(discovered[0].is_wfd_source);
  EXPECT_EQ(discovered[0].wfd_info.control_port, 8236);

  // Simulate P2P IP connection ready -> Sink binds UDP pipeline + connects
  // RTSP.
  base::WifiP2pConnection conn;
  conn.peer_device_address = "aa:bb:cc:dd:ee:01";
  conn.local_ip = "192.168.49.2";
  conn.peer_ip = "192.168.49.1";
  p2p_ptr->observer()->OnConnectionReady(conn);

  ASSERT_TRUE(obs.WaitForState(MiracastSinkState::kRtspNegotiating));
  EXPECT_GT(sink.GetMediaStats().local_rtp_port, 0);

  // Verify WFD Sink session availability switched to unavailable while busy.
  WfdDeviceInfo busy_info;
  ASSERT_EQ(
      WfdDeviceInfo::ParseSubelements(p2p_ptr->GetWfdSubelements(), &busy_info),
      OK);
  EXPECT_FALSE(busy_info.session_available);

  {
    std::unique_lock<std::mutex> lock(rtsp_mu);
    ASSERT_TRUE(rtsp_cv.wait_for(lock, std::chrono::milliseconds(2000),
                                 [&]() { return rtsp_ptr != nullptr; }));
  }
  ASSERT_NE(rtsp_ptr, nullptr);
  // Drive M5 SETUP -> M6 -> M7 -> kStreaming.
  RtspMessage m5 =
      RtspMessage::MakeRequest("SET_PARAMETER", "rtsp://localhost/wfd1.0", 1);
  m5.body = "wfd_trigger_method: SETUP\r\n";
  rtsp_ptr->InjectFromSource(m5.Serialize());

  ASSERT_TRUE(rtsp_ptr->WaitForSentCount(2));
  auto m6 = rtsp_ptr->GetSent(1);
  EXPECT_EQ(m6.method, "SETUP");

  RtspMessage m6_resp = RtspMessage::MakeResponse(200, "OK", *m6.GetCSeq());
  m6_resp.SetHeader("Session", "SINK99");
  m6_resp.SetHeader("Transport", "RTP/AVP/UDP;unicast;server_port=15550");
  rtsp_ptr->InjectFromSource(m6_resp.Serialize());

  ASSERT_TRUE(rtsp_ptr->WaitForSentCount(3));
  auto m7 = rtsp_ptr->GetSent(2);
  rtsp_ptr->InjectFromSource(
      RtspMessage::MakeResponse(200, "OK", *m7.GetCSeq()).Serialize());

  ASSERT_TRUE(obs.WaitForState(MiracastSinkState::kStreaming));

  // Disconnect cleans up session + pipeline + P2P.
  EXPECT_EQ(sink.Disconnect(), OK);
  EXPECT_GE(p2p_ptr->disconnect_calls, 1);

  sink.Shutdown();
}

TEST(MiracastSessionTest, RealLoopbackTcpEndToEndNegotiation) {
  int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(listen_fd, 0);
  int opt = 1;
  ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  ASSERT_EQ(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
            0);
  ASSERT_EQ(::listen(listen_fd, 1), 0);

  socklen_t len = sizeof(addr);
  ASSERT_EQ(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &len),
            0);
  const uint16_t port = ntohs(addr.sin_port);

  std::atomic<bool> server_ok{false};
  std::thread server_thread([listen_fd, &server_ok]() {
    int client_fd = ::accept(listen_fd, nullptr, nullptr);
    ::close(listen_fd);
    if (client_fd < 0) {
      return;
    }

    auto send_all = [client_fd](const std::string& s) {
      size_t off = 0;
      while (off < s.size()) {
        ssize_t n = ::send(client_fd, s.data() + off, s.size() - off, 0);
        if (n <= 0) {
          return false;
        }
        off += static_cast<size_t>(n);
      }
      return true;
    };

    RtspMessageFramer framer;
    std::vector<RtspMessage> rx;
    auto recv_next = [&]() -> bool {
      while (rx.empty()) {
        std::array<uint8_t, 2048> buf{};
        ssize_t n = ::recv(client_fd, buf.data(), buf.size(), 0);
        if (n <= 0) {
          return false;
        }
        if (framer.Feed(buf.data(), static_cast<size_t>(n), &rx) != OK) {
          return false;
        }
      }
      return true;
    };
    auto pop_msg = [&]() -> RtspMessage {
      RtspMessage m = std::move(rx.front());
      rx.erase(rx.begin());
      return m;
    };

    // 1. Send M1 OPTIONS *
    RtspMessage m1 = RtspMessage::MakeRequest("OPTIONS", "*", 1);
    m1.SetHeader("Require", "org.wfa.wfd1.0");
    if (!send_all(m1.Serialize())) {
      ::close(client_fd);
      return;
    }

    // Receive M1 response + M2 OPTIONS *
    if (!recv_next()) {
      ::close(client_fd);
      return;
    }
    RtspMessage m1_resp = pop_msg();
    if (!m1_resp.IsResponse() || m1_resp.status_code != 200) {
      ::close(client_fd);
      return;
    }
    if (!recv_next()) {
      ::close(client_fd);
      return;
    }
    RtspMessage m2_req = pop_msg();
    if (!m2_req.IsRequest() || m2_req.method != "OPTIONS" ||
        !m2_req.GetCSeq().has_value()) {
      ::close(client_fd);
      return;
    }
    RtspMessage m2_resp =
        RtspMessage::MakeResponse(200, "OK", *m2_req.GetCSeq());
    m2_resp.SetHeader("Public",
                      "org.wfa.wfd1.0, GET_PARAMETER, SET_PARAMETER, SETUP, "
                      "PLAY, TEARDOWN");
    if (!send_all(m2_resp.Serialize())) {
      ::close(client_fd);
      return;
    }

    // 2. Send M5 trigger SETUP
    RtspMessage m5 =
        RtspMessage::MakeRequest("SET_PARAMETER", "rtsp://127.0.0.1/wfd1.0", 2);
    m5.SetHeader("Content-Type", "text/parameters");
    m5.body = "wfd_trigger_method: SETUP\r\n";
    if (!send_all(m5.Serialize())) {
      ::close(client_fd);
      return;
    }
    if (!recv_next()) {
      ::close(client_fd);
      return;
    }
    pop_msg();  // M5 200 OK
    if (!recv_next()) {
      ::close(client_fd);
      return;
    }
    RtspMessage m6_req = pop_msg();
    if (!m6_req.IsRequest() || m6_req.method != "SETUP") {
      ::close(client_fd);
      return;
    }
    RtspMessage m6_resp =
        RtspMessage::MakeResponse(200, "OK", *m6_req.GetCSeq());
    m6_resp.SetHeader("Session", "LOOPBACK_1;timeout=60");
    m6_resp.SetHeader("Transport", "RTP/AVP/UDP;unicast;server_port=16000");
    if (!send_all(m6_resp.Serialize())) {
      ::close(client_fd);
      return;
    }

    // 3. Receive M7 PLAY and reply 200 OK
    if (!recv_next()) {
      ::close(client_fd);
      return;
    }
    RtspMessage m7_req = pop_msg();
    if (!m7_req.IsRequest() || m7_req.method != "PLAY") {
      ::close(client_fd);
      return;
    }
    if (!send_all(RtspMessage::MakeResponse(200, "OK", *m7_req.GetCSeq())
                      .Serialize())) {
      ::close(client_fd);
      return;
    }

    // 4. Receive M8 TEARDOWN and reply 200 OK
    if (!recv_next()) {
      ::close(client_fd);
      return;
    }
    RtspMessage m8_req = pop_msg();
    if (m8_req.IsRequest() && m8_req.method == "TEARDOWN") {
      send_all(
          RtspMessage::MakeResponse(200, "OK", *m8_req.GetCSeq()).Serialize());
      server_ok.store(true);
    }
    ::close(client_fd);
  });

  MiracastSessionConfig cfg;
  cfg.capabilities = WfdCapabilities::CreateDefaultSink(19500, 0);
  MiracastSession session(cfg);
  RecordingSessionListener listener;
  session.SetListener(&listener);

  ASSERT_EQ(session.Start("127.0.0.1", port), OK);
  ASSERT_TRUE(listener.WaitForState(MiracastSessionState::kPlaying, 3000));
  EXPECT_EQ(session.GetSessionId(), "LOOPBACK_1");
  EXPECT_EQ(session.GetTransportInfo().server_rtp_port, 16000);

  ASSERT_EQ(session.Teardown(), OK);
  ASSERT_TRUE(listener.WaitForClosed(3000));

  server_thread.join();
  EXPECT_TRUE(server_ok.load());
  session.Stop();
}

TEST(MiracastSinkTest, SharesExternalIoThreadWithoutStoppingIt) {
  base::net::SocketThread shared_io_thread;
  shared_io_thread.Start();

  auto fake_p2p = std::make_unique<FakeWifiP2pManager>();
  FakeWifiP2pManager* p2p_ptr = fake_p2p.get();

  std::atomic<bool> saw_shared_io_thread{false};
  std::atomic<bool> callback_off_io_thread{false};

  MiracastConfig cfg;
  cfg.device_name = "Shared IO Sink";
  cfg.rtp_port = 0;
  cfg.io_thread = &shared_io_thread;
  cfg.session_config.transport_factory = [&](base::net::SocketThread* io,
                                             base::TaskRunner* cb_runner) {
    saw_shared_io_thread.store(io == &shared_io_thread);
    return std::make_unique<FakeRtspTransport>(cb_runner);
  };

  class IoThreadCheckObserver final : public MiracastObserver {
   public:
    IoThreadCheckObserver(base::net::SocketThread* io,
                          std::atomic<bool>* off_io)
        : io_(io), off_io_(off_io) {}
    void OnStateChanged(MiracastSinkState state) override {
      if (state == MiracastSinkState::kRtspNegotiating) {
        off_io_->store(!io_->IsCurrent());
      }
    }
    void OnError(status_t /*error*/, const std::string& /*detail*/) override {}

   private:
    base::net::SocketThread* io_;
    std::atomic<bool>* off_io_;
  };

  MiracastSink sink(cfg, std::move(fake_p2p));
  IoThreadCheckObserver obs(&shared_io_thread, &callback_off_io_thread);
  sink.SetObserver(&obs);

  ASSERT_EQ(sink.Initialize(), OK);
  ASSERT_EQ(sink.Start(), OK);

  base::WifiP2pConnection conn;
  conn.local_ip = "192.168.49.2";
  conn.peer_ip = "192.168.49.1";
  ASSERT_NE(p2p_ptr->observer(), nullptr);
  p2p_ptr->observer()->OnConnectionReady(conn);

  for (int i = 0; i < 100 && !saw_shared_io_thread.load(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_TRUE(saw_shared_io_thread.load());
  EXPECT_TRUE(callback_off_io_thread.load());

  sink.Shutdown();

  // The externally owned shared_io_thread must still be running after Shutdown.
  std::atomic<bool> io_still_alive{false};
  shared_io_thread.Invoke([&]() { io_still_alive.store(true); });
  EXPECT_TRUE(io_still_alive.load());

  shared_io_thread.Stop();
}

}  // namespace
}  // namespace miracast
}  // namespace cast
}  // namespace ave
