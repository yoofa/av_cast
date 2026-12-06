/*
 * airplay_session_test.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "av_cast/airplay/airplay_config.h"
#include "av_cast/airplay/airplay_observer.h"
#include "av_cast/airplay/airplay_pipeline.h"
#include "av_cast/airplay/airplay_sink.h"
#include "av_cast/airplay/auth/airplay_crypto.h"
#include "av_cast/airplay/auth/airplay_pairing.h"
#include "av_cast/airplay/plist.h"
#include "av_cast/airplay/video/mirror_packet.h"
#include "base/net/socket_thread.h"
#include "test/gtest.h"

namespace ave {
namespace cast {
namespace airplay {
namespace {

int ConnectTcpLoopback(uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  struct timeval tv{};
  tv.tv_sec = 5;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

bool SendAll(int fd, const uint8_t* data, size_t size) {
  size_t off = 0;
  while (off < size) {
    const ssize_t n = ::send(fd, data + off, size - off, MSG_NOSIGNAL);
    if (n <= 0) {
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

struct RawRtspResponse {
  int status_code = 0;
  std::string headers;
  std::vector<uint8_t> body;
};

bool SendRtspAndReadResponse(int fd,
                             const std::string& method,
                             const std::string& url,
                             int cseq,
                             const std::string& content_type,
                             const std::vector<uint8_t>& body,
                             RawRtspResponse* out) {
  std::ostringstream oss;
  oss << method << ' ' << url << " RTSP/1.0\r\n"
      << "CSeq: " << cseq << "\r\n"
      << "User-Agent: AirPlay/550.10\r\n";
  if (!content_type.empty()) {
    oss << "Content-Type: " << content_type << "\r\n";
  }
  oss << "Content-Length: " << body.size() << "\r\n\r\n";
  const std::string head = oss.str();
  if (!SendAll(fd, reinterpret_cast<const uint8_t*>(head.data()),
               head.size())) {
    return false;
  }
  if (!body.empty() && !SendAll(fd, body.data(), body.size())) {
    return false;
  }

  std::vector<uint8_t> rx;
  size_t header_end = std::string::npos;
  size_t content_length = 0;
  std::array<uint8_t, 4096> buf{};

  while (true) {
    const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
    if (n <= 0) {
      return false;
    }
    rx.insert(rx.end(), buf.data(), buf.data() + n);

    if (header_end == std::string::npos) {
      const std::string s(reinterpret_cast<const char*>(rx.data()), rx.size());
      const size_t pos = s.find("\r\n\r\n");
      if (pos != std::string::npos) {
        header_end = pos;
        out->headers = s.substr(0, pos);
        std::istringstream iss(out->headers);
        std::string proto;
        iss >> proto >> out->status_code;
        std::string line;
        while (std::getline(iss, line)) {
          const size_t cl = line.find("Content-Length:");
          if (cl != std::string::npos) {
            content_length = static_cast<size_t>(
                std::stoull(line.substr(cl + std::strlen("Content-Length:"))));
          }
        }
      }
    }

    if (header_end != std::string::npos &&
        rx.size() >= header_end + 4 + content_length) {
      out->body.assign(rx.begin() + static_cast<std::ptrdiff_t>(header_end + 4),
                       rx.begin() + static_cast<std::ptrdiff_t>(
                                        header_end + 4 + content_length));
      return true;
    }
  }
}

void WriteLe32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v & 0xFFU);
  p[1] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
  p[2] = static_cast<uint8_t>((v >> 16U) & 0xFFU);
  p[3] = static_cast<uint8_t>((v >> 24U) & 0xFFU);
}

void WriteLe64(uint8_t* p, uint64_t v) {
  WriteLe32(p, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
  WriteLe32(p + 4, static_cast<uint32_t>(v >> 32U));
}

void WriteLeFloat(uint8_t* p, float f) {
  uint32_t bits = 0;
  std::memcpy(&bits, &f, sizeof(bits));
  WriteLe32(p, bits);
}

void WriteBe16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
  p[1] = static_cast<uint8_t>(v & 0xFFU);
}

void WriteBe32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>((v >> 24U) & 0xFFU);
  p[1] = static_cast<uint8_t>((v >> 16U) & 0xFFU);
  p[2] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
  p[3] = static_cast<uint8_t>(v & 0xFFU);
}

class RecordingPipelineListener final : public AirPlayPipeline::Listener {
 public:
  void OnVideoFormatChanged(
      const std::shared_ptr<media::MediaMeta>& format) override {
    std::scoped_lock lock(mu_);
    video_formats_.push_back(format);
    cv_.notify_all();
  }

  void OnVideoFrame(const std::shared_ptr<media::MediaFrame>& frame) override {
    std::scoped_lock lock(mu_);
    video_frames_.push_back(frame);
    cv_.notify_all();
  }

  void OnAudioFormatChanged(
      const std::shared_ptr<media::MediaMeta>& format) override {
    std::scoped_lock lock(mu_);
    audio_formats_.push_back(format);
    cv_.notify_all();
  }

  void OnAudioFrame(const std::shared_ptr<media::MediaFrame>& frame) override {
    std::scoped_lock lock(mu_);
    audio_frames_.push_back(frame);
    cv_.notify_all();
  }

  bool WaitForVideoFrames(size_t count, int timeout_ms = 3000) {
    std::unique_lock lock(mu_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                        [&]() { return video_frames_.size() >= count; });
  }

  bool WaitForAudioFrames(size_t count, int timeout_ms = 3000) {
    std::unique_lock lock(mu_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                        [&]() { return audio_frames_.size() >= count; });
  }

  std::vector<std::shared_ptr<media::MediaMeta>> video_formats() {
    std::scoped_lock lock(mu_);
    return video_formats_;
  }
  std::vector<std::shared_ptr<media::MediaFrame>> video_frames() {
    std::scoped_lock lock(mu_);
    return video_frames_;
  }
  std::vector<std::shared_ptr<media::MediaFrame>> audio_frames() {
    std::scoped_lock lock(mu_);
    return audio_frames_;
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::vector<std::shared_ptr<media::MediaMeta>> video_formats_;
  std::vector<std::shared_ptr<media::MediaFrame>> video_frames_;
  std::vector<std::shared_ptr<media::MediaMeta>> audio_formats_;
  std::vector<std::shared_ptr<media::MediaFrame>> audio_frames_;
};

class RecordingObserver final : public AirPlayObserver {
 public:
  void OnStateChanged(AirPlaySinkState state) override {
    std::scoped_lock lock(mu_);
    states_.push_back(state);
  }
  void OnClientConnected(const AirPlayClientInfo& client) override {
    std::scoped_lock lock(mu_);
    connected_client_ = client;
    connected_count_++;
  }
  void OnClientDisconnected(const AirPlayClientInfo& /*client*/) override {
    std::scoped_lock lock(mu_);
    disconnected_count_++;
  }
  void OnAudioVolumeChanged(float volume_db) override {
    std::scoped_lock lock(mu_);
    last_volume_ = volume_db;
  }
  void OnError(status_t /*error*/, const std::string& /*detail*/) override {}

  int connected_count() const {
    std::scoped_lock lock(mu_);
    return connected_count_;
  }
  float last_volume() const {
    std::scoped_lock lock(mu_);
    return last_volume_;
  }
  AirPlayClientInfo connected_client() const {
    std::scoped_lock lock(mu_);
    return connected_client_;
  }

 private:
  mutable std::mutex mu_;
  std::vector<AirPlaySinkState> states_;
  AirPlayClientInfo connected_client_;
  int connected_count_ = 0;
  int disconnected_count_ = 0;
  float last_volume_ = 0.0f;
};

TEST(AirPlaySessionTest, FullEndToEndScreenMirrorAndRaopAudio) {
  // Verify external shared SocketThread stays alive across AirPlaySink
  // Initialize -> Start -> Shutdown.
  auto shared_io = std::make_unique<base::net::SocketThread>();
  shared_io->Start();

  AirPlayConfig cfg;
  cfg.device_name = "AVE-AirPlay-Test";
  cfg.server_port = 0;  // Ephemeral TCP port
  cfg.enable_mdns = false;
  cfg.io_thread = shared_io.get();

  RecordingObserver observer;
  RecordingPipelineListener listener;

  AirPlaySink sink;
  sink.SetObserver(&observer);
  ASSERT_EQ(sink.Initialize(cfg), OK);
  sink.SetPipelineListener(&listener);
  ASSERT_EQ(sink.Start(), OK);
  ASSERT_GT(sink.server_port(), 0);

  const int fd = ConnectTcpLoopback(sink.server_port());
  ASSERT_GE(fd, 0);

  int cseq = 1;
  RawRtspResponse resp;

  // 1. GET /info
  ASSERT_TRUE(
      SendRtspAndReadResponse(fd, "GET", "/info", cseq++, "", {}, &resp));
  EXPECT_EQ(resp.status_code, 200);
  PlistValue info_plist;
  ASSERT_EQ(
      PlistValue::FromBinary(resp.body.data(), resp.body.size(), &info_plist),
      OK);
  ASSERT_TRUE(info_plist.is_dict());
  EXPECT_EQ(info_plist.Find("model")->AsString(), "AppleTV3,2");
  ASSERT_EQ(info_plist.Find("pk")->AsData().size(), kEd25519KeySize);

  Ed25519Key server_ed_pub{};
  std::memcpy(server_ed_pub.data(), info_plist.Find("pk")->AsData().data(),
              kEd25519KeySize);

  // 2. POST /pair-setup
  Ed25519KeyPair client_ed;
  X25519KeyPair client_ecdh;
  ASSERT_EQ(Ed25519KeyPair::Generate(&client_ed), OK);
  ASSERT_EQ(X25519KeyPair::Generate(&client_ecdh), OK);
  const Ed25519Key client_ed_pub = client_ed.PublicKey();
  std::vector<uint8_t> ps_body(client_ed_pub.begin(), client_ed_pub.end());

  ASSERT_TRUE(SendRtspAndReadResponse(fd, "POST", "/pair-setup", cseq++,
                                      "application/octet-stream", ps_body,
                                      &resp));
  EXPECT_EQ(resp.status_code, 200);
  ASSERT_EQ(resp.body.size(), kEd25519KeySize);
  EXPECT_EQ(
      std::memcmp(resp.body.data(), server_ed_pub.data(), kEd25519KeySize), 0);

  // 3. POST /pair-verify step 1 & step 2
  const X25519Key client_ecdh_pub = client_ecdh.PublicKey();
  std::vector<uint8_t> pv1(68, 0);
  pv1[0] = 1;
  std::memcpy(pv1.data() + 4, client_ecdh_pub.data(), kX25519KeySize);
  std::memcpy(pv1.data() + 36, client_ed_pub.data(), kEd25519KeySize);
  ASSERT_TRUE(SendRtspAndReadResponse(fd, "POST", "/pair-verify", cseq++,
                                      "application/octet-stream", pv1, &resp));
  EXPECT_EQ(resp.status_code, 200);
  ASSERT_EQ(resp.body.size(), 96U);

  X25519Key server_ecdh_pub{};
  std::memcpy(server_ecdh_pub.data(), resp.body.data(), kX25519KeySize);
  X25519Key shared_secret{};
  ASSERT_EQ(client_ecdh.DeriveSharedSecret(server_ecdh_pub, &shared_secret),
            OK);

  const std::string_view kKeySalt = "Pair-Verify-AES-Key";
  const std::string_view kIvSalt = "Pair-Verify-AES-IV";
  const Sha512Digest kd = Sha512(
      {{reinterpret_cast<const uint8_t*>(kKeySalt.data()), kKeySalt.size()},
       {shared_secret.data(), shared_secret.size()}});
  const Sha512Digest id = Sha512(
      {{reinterpret_cast<const uint8_t*>(kIvSalt.data()), kIvSalt.size()},
       {shared_secret.data(), shared_secret.size()}});
  Aes128Key pv_key{};
  Aes128Key pv_iv{};
  std::memcpy(pv_key.data(), kd.data(), kAes128KeySize);
  std::memcpy(pv_iv.data(), id.data(), kAes128KeySize);

  Aes128CtrCipher client_ctr;
  ASSERT_EQ(client_ctr.Init(pv_key, pv_iv), OK);
  Ed25519Signature server_sig{};
  ASSERT_EQ(client_ctr.Process(resp.body.data() + 32, server_sig.data(),
                               kEd25519SigSize),
            OK);

  std::array<uint8_t, 64> client_msg{};
  std::memcpy(client_msg.data(), client_ecdh_pub.data(), 32);
  std::memcpy(client_msg.data() + 32, server_ecdh_pub.data(), 32);
  Ed25519Signature client_sig{};
  ASSERT_EQ(client_ed.Sign(client_msg.data(), client_msg.size(), &client_sig),
            OK);
  std::vector<uint8_t> pv2(68, 0);
  ASSERT_EQ(
      client_ctr.Process(client_sig.data(), pv2.data() + 4, kEd25519SigSize),
      OK);
  ASSERT_TRUE(SendRtspAndReadResponse(fd, "POST", "/pair-verify", cseq++,
                                      "application/octet-stream", pv2, &resp));
  EXPECT_EQ(resp.status_code, 200);

  // 4. POST /fp-setup stage 1 & stage 2
  std::vector<uint8_t> fp1(kFairPlaySetupReqSize, 0);
  fp1[0] = 'F';
  fp1[1] = 'P';
  fp1[2] = 'L';
  fp1[3] = 'Y';
  fp1[4] = 3;
  fp1[5] = 1;
  fp1[6] = 1;
  fp1[14] = 3;
  ASSERT_TRUE(SendRtspAndReadResponse(fd, "POST", "/fp-setup", cseq++,
                                      "application/octet-stream", fp1, &resp));
  EXPECT_EQ(resp.status_code, 200);
  ASSERT_EQ(resp.body.size(), kFairPlaySetupRespSize);

  std::vector<uint8_t> fp2(kFairPlayHandshakeReqSize, 0x33);
  fp2[0] = 'F';
  fp2[1] = 'P';
  fp2[2] = 'L';
  fp2[3] = 'Y';
  fp2[4] = 3;
  fp2[5] = 1;
  fp2[6] = 3;
  fp2[12] = 3;
  ASSERT_TRUE(SendRtspAndReadResponse(fd, "POST", "/fp-setup", cseq++,
                                      "application/octet-stream", fp2, &resp));
  EXPECT_EQ(resp.status_code, 200);
  ASSERT_EQ(resp.body.size(), kFairPlayHandshakeRespSize);

  // Compute the exact FairPlay decrypted AES key using the same fp2 + ekey.
  std::vector<uint8_t> ekey(kFairPlayEkeySize, 0x77);
  std::vector<uint8_t> eiv = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
                              0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F};
  AirPlayPairing local_fp(&client_ed);
  std::vector<uint8_t> dummy_fp_resp;
  ASSERT_EQ(local_fp.HandleFpSetup(fp2.data(), fp2.size(), &dummy_fp_resp), OK);
  Aes128Key fairplay_key{};
  ASSERT_EQ(
      local_fp.DecryptFairPlayKey(ekey.data(), ekey.size(), &fairplay_key), OK);
  const Aes128Key session_aes_key =
      DeriveSessionAudioKey(fairplay_key, shared_secret);
  Aes128Key session_aes_iv{};
  std::memcpy(session_aes_iv.data(), eiv.data(), kAes128KeySize);

  // 5. SETUP phase 1
  PlistValue setup1 = PlistValue::MakeDict();
  setup1.Set("ekey", PlistValue::MakeData(ekey));
  setup1.Set("eiv", PlistValue::MakeData(eiv));
  setup1.Set("deviceID", PlistValue::MakeString("AA:BB:CC:DD:EE:FF"));
  setup1.Set("name", PlistValue::MakeString("iPhone Test"));
  setup1.Set("model", PlistValue::MakeString("iPhone15,2"));
  setup1.Set("timingProtocol", PlistValue::MakeString("None"));
  setup1.Set("timingPort", PlistValue::MakeUint(0));

  std::vector<uint8_t> setup1_bin;
  ASSERT_EQ(setup1.ToBinary(&setup1_bin), OK);
  ASSERT_TRUE(SendRtspAndReadResponse(fd, "SETUP", "rtsp://127.0.0.1/1", cseq++,
                                      "application/x-apple-binary-plist",
                                      setup1_bin, &resp));
  EXPECT_EQ(resp.status_code, 200);
  PlistValue setup1_resp;
  ASSERT_EQ(
      PlistValue::FromBinary(resp.body.data(), resp.body.size(), &setup1_resp),
      OK);
  EXPECT_GT(setup1_resp.Find("timingPort")->AsUint(0), 0ULL);
  EXPECT_EQ(observer.connected_count(), 1);
  EXPECT_EQ(observer.connected_client().name, "iPhone Test");

  // 6. SETUP phase 2 (video stream 110 + audio stream 96)
  constexpr uint64_t kStreamConnId = 9876543210ULL;
  PlistValue setup2 = PlistValue::MakeDict();
  PlistValue streams = PlistValue::MakeArray();
  {
    PlistValue v = PlistValue::MakeDict();
    v.Set("type", PlistValue::MakeUint(110));
    v.Set("streamConnectionID", PlistValue::MakeUint(kStreamConnId));
    streams.Append(std::move(v));
  }
  {
    PlistValue a = PlistValue::MakeDict();
    a.Set("type", PlistValue::MakeUint(96));
    a.Set("ct", PlistValue::MakeUint(8));  // AAC-ELD
    a.Set("spf", PlistValue::MakeUint(480));
    a.Set("controlPort", PlistValue::MakeUint(0));
    streams.Append(std::move(a));
  }
  setup2.Set("streams", std::move(streams));

  std::vector<uint8_t> setup2_bin;
  ASSERT_EQ(setup2.ToBinary(&setup2_bin), OK);
  ASSERT_TRUE(SendRtspAndReadResponse(fd, "SETUP", "rtsp://127.0.0.1/1", cseq++,
                                      "application/x-apple-binary-plist",
                                      setup2_bin, &resp));
  EXPECT_EQ(resp.status_code, 200);
  PlistValue setup2_resp;
  ASSERT_EQ(
      PlistValue::FromBinary(resp.body.data(), resp.body.size(), &setup2_resp),
      OK);
  const auto* resp_streams = setup2_resp.Find("streams");
  ASSERT_NE(resp_streams, nullptr);
  ASSERT_EQ(resp_streams->AsArray().size(), 2U);

  const auto mirror_port = static_cast<uint16_t>(
      resp_streams->AsArray()[0].Find("dataPort")->AsUint(0));
  const auto audio_port = static_cast<uint16_t>(
      resp_streams->AsArray()[1].Find("dataPort")->AsUint(0));
  ASSERT_GT(mirror_port, 0);
  ASSERT_GT(audio_port, 0);

  // 7. RECORD + SET_PARAMETER volume
  ASSERT_TRUE(SendRtspAndReadResponse(fd, "RECORD", "rtsp://127.0.0.1/1",
                                      cseq++, "", {}, &resp));
  EXPECT_EQ(resp.status_code, 200);

  const std::string vol_body = "volume: -12.500000\r\n";
  ASSERT_TRUE(SendRtspAndReadResponse(
      fd, "SET_PARAMETER", "rtsp://127.0.0.1/1", cseq++, "text/parameters",
      std::vector<uint8_t>(vol_body.begin(), vol_body.end()), &resp));
  EXPECT_EQ(resp.status_code, 200);
  EXPECT_NEAR(observer.last_volume(), -12.5f, 0.01f);

  // 8. Stream encrypted H.264 video over mirror TCP port.
  const int vfd = ConnectTcpLoopback(mirror_port);
  ASSERT_GE(vfd, 0);

  Aes128Key video_key{};
  Aes128Key video_iv{};
  DeriveMirrorStreamKeyAndIv(session_aes_key, kStreamConnId, &video_key,
                             &video_iv);
  Aes128CtrCipher video_enc;
  ASSERT_EQ(video_enc.Init(video_key, video_iv), OK);

  const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1E};
  const std::vector<uint8_t> pps = {0x68, 0xCE, 0x3C, 0x80};
  std::vector<uint8_t> avcc = {0x01, 0x42, 0xC0, 0x1E, 0xFF, 0xE1, 0x00, 0x04};
  avcc.insert(avcc.end(), sps.begin(), sps.end());
  avcc.push_back(0x01);
  avcc.push_back(0x00);
  avcc.push_back(0x04);
  avcc.insert(avcc.end(), pps.begin(), pps.end());

  const uint64_t ts = 0x0000001000000000ULL;
  std::vector<uint8_t> vhdr1(kMirrorHeaderSize, 0);
  WriteLe32(vhdr1.data(), static_cast<uint32_t>(avcc.size()));
  vhdr1[4] = 0x01;
  vhdr1[6] = 0x16;
  vhdr1[7] = 0x01;
  WriteLe64(vhdr1.data() + 8, ts);
  WriteLeFloat(vhdr1.data() + 16, 1920.0f);
  WriteLeFloat(vhdr1.data() + 20, 1080.0f);
  WriteLeFloat(vhdr1.data() + 56, 1920.0f);
  WriteLeFloat(vhdr1.data() + 60, 1080.0f);
  ASSERT_TRUE(SendAll(vfd, vhdr1.data(), vhdr1.size()));
  ASSERT_TRUE(SendAll(vfd, avcc.data(), avcc.size()));

  const std::vector<uint8_t> idr_nal = {0x65, 0x88, 0x84, 0x21, 0xAA, 0xBB};
  std::vector<uint8_t> avcc_idr(4 + idr_nal.size());
  WriteBe32(avcc_idr.data(), static_cast<uint32_t>(idr_nal.size()));
  std::memcpy(avcc_idr.data() + 4, idr_nal.data(), idr_nal.size());
  std::vector<uint8_t> enc_idr(avcc_idr.size());
  ASSERT_EQ(video_enc.Process(avcc_idr.data(), enc_idr.data(), avcc_idr.size()),
            OK);

  std::vector<uint8_t> vhdr2(kMirrorHeaderSize, 0);
  WriteLe32(vhdr2.data(), static_cast<uint32_t>(enc_idr.size()));
  vhdr2[4] = 0x00;
  vhdr2[5] = 0x10;
  WriteLe64(vhdr2.data() + 8, ts);
  ASSERT_TRUE(SendAll(vfd, vhdr2.data(), vhdr2.size()));
  ASSERT_TRUE(SendAll(vfd, enc_idr.data(), enc_idr.size()));

  ASSERT_TRUE(listener.WaitForVideoFrames(1));
  const auto vformats = listener.video_formats();
  ASSERT_EQ(vformats.size(), 1U);
  EXPECT_EQ(vformats[0]->width(), 1920);
  EXPECT_EQ(vformats[0]->height(), 1080);

  const auto vframes = listener.video_frames();
  ASSERT_EQ(vframes.size(), 1U);
  // Expect Annex-B SPS + PPS + IDR.
  EXPECT_EQ(vframes[0]->size(),
            4 + sps.size() + 4 + pps.size() + 4 + idr_nal.size());

  // 9. Send encrypted RAOP audio UDP packets (including no-data marker + 3x
  // AAC-ELD duplicate seq to verify deduplication).
  const int ufd = ::socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_GE(ufd, 0);
  sockaddr_in audio_dst{};
  audio_dst.sin_family = AF_INET;
  audio_dst.sin_port = htons(audio_port);
  audio_dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

  // Send 16-byte AAC-ELD no-data marker (must be ignored).
  std::array<uint8_t, 16> nodata = {0x80, 0x60, 0x00, 0x01, 0x00, 0x00,
                                    0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                    0x00, 0x68, 0x34, 0x00};
  ::sendto(ufd, nodata.data(), nodata.size(), 0,
           reinterpret_cast<sockaddr*>(&audio_dst), sizeof(audio_dst));

  // Send encrypted audio packet seq=2 three times (AAC-ELD 3x redundancy).
  const std::vector<uint8_t> audio_plain = {
      0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A,
      0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x21, 0x22, 0x23};
  Aes128CbcDecryptor audio_cbc;
  ASSERT_EQ(audio_cbc.Init(session_aes_key, session_aes_iv), OK);
  std::vector<uint8_t> audio_enc(audio_plain.size());
  ASSERT_EQ(audio_cbc.EncryptPacketForTesting(
                audio_plain.data(), audio_enc.data(), audio_plain.size()),
            OK);

  std::vector<uint8_t> rtp_pkt(12 + audio_enc.size(), 0);
  rtp_pkt[0] = 0x80;
  rtp_pkt[1] = 0x60;
  WriteBe16(rtp_pkt.data() + 2, 2);
  WriteBe32(rtp_pkt.data() + 4, 480);
  std::memcpy(rtp_pkt.data() + 12, audio_enc.data(), audio_enc.size());

  for (int dup = 0; dup < 3; ++dup) {
    ::sendto(ufd, rtp_pkt.data(), rtp_pkt.size(), 0,
             reinterpret_cast<sockaddr*>(&audio_dst), sizeof(audio_dst));
  }

  ASSERT_TRUE(listener.WaitForAudioFrames(1));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  const auto aframes = listener.audio_frames();
  ASSERT_EQ(aframes.size(), 1U);  // 3x duplicates deduplicated to 1 frame!
  ASSERT_EQ(aframes[0]->size(), audio_plain.size());
  EXPECT_EQ(
      std::memcmp(aframes[0]->data(), audio_plain.data(), audio_plain.size()),
      0);

  // 10. TEARDOWN
  ASSERT_TRUE(SendRtspAndReadResponse(fd, "TEARDOWN", "rtsp://127.0.0.1/1",
                                      cseq++, "", {}, &resp));
  EXPECT_EQ(resp.status_code, 200);

  ::close(ufd);
  ::close(vfd);
  ::close(fd);

  sink.Shutdown();

  // Verify external shared SocketThread is still running and usable after
  // AirPlaySink::Shutdown()!
  bool ran = false;
  shared_io->Invoke([&ran]() { ran = true; });
  EXPECT_TRUE(ran);

  shared_io->Stop();
}

TEST(AirPlaySessionTest, SharesExternalMdnsManagerWithoutTakingOwnership) {
  class FakeMdnsOperation final : public base::net::mdns::MdnsOperation {
   public:
    explicit FakeMdnsOperation(std::atomic<int>* active_count)
        : active_count_(active_count) {
      active_count_->fetch_add(1);
    }
    ~FakeMdnsOperation() override { Stop(); }
    void Stop() override {
      if (active_.exchange(false)) {
        active_count_->fetch_sub(1);
      }
    }
    bool is_active() const override { return active_.load(); }

   private:
    std::atomic<int>* active_count_;
    std::atomic<bool> active_{true};
  };

  class FakeMdnsManager final : public base::net::mdns::MdnsManager {
   public:
    base::net::mdns::MdnsError Initialize() override {
      ++init_calls;
      return base::net::mdns::MdnsError::kOk;
    }
    void Deinitialize() override { ++deinit_calls; }
    base::net::mdns::MdnsError RegisterService(
        base::net::mdns::MdnsServiceInfo service_info,
        base::net::mdns::MdnsRegistrationCallbacks callbacks,
        std::unique_ptr<base::net::mdns::MdnsRegistration>* registration)
        override {
      registered_types.push_back(service_info.service_type);
      *registration = std::make_unique<FakeMdnsOperation>(&active_regs);
      if (callbacks.on_registered) {
        callbacks.on_registered(service_info);
      }
      return base::net::mdns::MdnsError::kOk;
    }
    base::net::mdns::MdnsError StartDiscovery(
        std::string /*service_type*/,
        base::net::mdns::MdnsNetworkScope /*network_scope*/,
        base::net::mdns::MdnsDiscoveryCallbacks /*callbacks*/,
        std::unique_ptr<base::net::mdns::MdnsDiscovery>* /*discovery*/)
        override {
      return base::net::mdns::MdnsError::kUnsupported;
    }
    base::net::mdns::MdnsError ResolveService(
        base::net::mdns::MdnsServiceInfo /*service_info*/,
        base::net::mdns::MdnsResolveCallbacks /*callbacks*/,
        std::unique_ptr<base::net::mdns::MdnsResolution>* /*resolution*/)
        override {
      return base::net::mdns::MdnsError::kUnsupported;
    }

    int init_calls = 0;
    int deinit_calls = 0;
    std::atomic<int> active_regs{0};
    std::vector<std::string> registered_types;
  };

  auto shared_io = std::make_unique<base::net::SocketThread>();
  shared_io->Start();
  FakeMdnsManager shared_mdns;

  AirPlayConfig cfg;
  cfg.device_name = "AVE-Shared-mDNS";
  cfg.server_port = 0;
  cfg.enable_mdns = true;
  cfg.io_thread = shared_io.get();
  cfg.mdns_manager = &shared_mdns;

  AirPlaySink sink;
  ASSERT_EQ(sink.Initialize(cfg), OK);
  EXPECT_EQ(shared_mdns.init_calls, 0);

  ASSERT_EQ(sink.Start(), OK);
  EXPECT_EQ(shared_mdns.active_regs.load(), 2);
  ASSERT_EQ(shared_mdns.registered_types.size(), 2U);
  EXPECT_EQ(shared_mdns.registered_types[0], "_airplay._tcp.");
  EXPECT_EQ(shared_mdns.registered_types[1], "_raop._tcp.");

  sink.Stop();
  EXPECT_EQ(shared_mdns.active_regs.load(), 0);
  EXPECT_EQ(shared_mdns.deinit_calls, 0);

  sink.Shutdown();
  EXPECT_EQ(shared_mdns.deinit_calls, 0);

  shared_io->Stop();
}

}  // namespace
}  // namespace airplay
}  // namespace cast
}  // namespace ave
