/*
 * miracast_pipeline_test.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/miracast/miracast_pipeline.h"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace ave {
namespace cast {
namespace miracast {
namespace {

std::vector<uint8_t> BuildRtpMp2tPacket(uint16_t seq,
                                        size_t num_ts_packets,
                                        uint8_t pt = 33,
                                        bool with_padding = false) {
  std::vector<uint8_t> pkt;
  pkt.reserve(12 + num_ts_packets * 188 + (with_padding ? 4 : 0));

  // RFC 3550 12-byte RTP header.
  pkt.push_back(with_padding ? 0xA0 : 0x80);  // V=2, P, X=0, CC=0
  pkt.push_back(pt & 0x7F);
  pkt.push_back(static_cast<uint8_t>((seq >> 8) & 0xFF));
  pkt.push_back(static_cast<uint8_t>(seq & 0xFF));
  // Timestamp (4 bytes) + SSRC (4 bytes).
  for (int i = 0; i < 8; ++i) {
    pkt.push_back(0);
  }

  // Append null TS packets (PID 0x1FFF, valid sync 0x47).
  for (size_t i = 0; i < num_ts_packets; ++i) {
    pkt.push_back(0x47);
    pkt.push_back(0x1F);
    pkt.push_back(0xFF);
    pkt.push_back(0x10);
    pkt.insert(pkt.end(), 184, 0xFF);
  }

  if (with_padding) {
    pkt.push_back(0x00);
    pkt.push_back(0x00);
    pkt.push_back(0x00);
    pkt.push_back(0x04);  // 4 bytes of padding.
  }
  return pkt;
}

class RecordingPipelineListener final : public MiracastPipeline::Listener {
 public:
  void OnPacketLoss(uint32_t lost_packets) override {
    std::lock_guard<std::mutex> lock(mu_);
    total_lost_ += lost_packets;
    loss_events_ += 1;
    cv_.notify_all();
  }

  void OnTsPacket(const uint8_t* /*ts_packet*/, size_t size) override {
    std::lock_guard<std::mutex> lock(mu_);
    if (size == 188) {
      ts_callbacks_ += 1;
    }
    cv_.notify_all();
  }

  bool WaitForTsCallbacks(size_t target, int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                        [&]() { return ts_callbacks_ >= target; });
  }

  std::mutex mu_;
  std::condition_variable cv_;
  uint32_t total_lost_ = 0;
  int loss_events_ = 0;
  size_t ts_callbacks_ = 0;
};

TEST(MiracastPipelineTest, RtpDepacketizeAndSequenceLossDetection) {
  MiracastPipelineConfig cfg;
  cfg.rtp_port = 0;
  MiracastPipeline pipeline(cfg);
  RecordingPipelineListener listener;
  pipeline.SetListener(&listener);

  // Feed seq 65535 -> 0 (wrap-around, zero loss) -> 4 (3 packets lost).
  auto p1 = BuildRtpMp2tPacket(65535, 2, /*pt=*/33, /*with_padding=*/true);
  auto p2 = BuildRtpMp2tPacket(0, 3);
  auto p3 = BuildRtpMp2tPacket(4, 2);

  EXPECT_EQ(pipeline.FeedRtpPacket(p1.data(), p1.size()), OK);
  EXPECT_EQ(pipeline.FeedRtpPacket(p2.data(), p2.size()), OK);
  EXPECT_EQ(listener.loss_events_, 0);

  EXPECT_EQ(pipeline.FeedRtpPacket(p3.data(), p3.size()), OK);
  EXPECT_EQ(listener.loss_events_, 1);
  EXPECT_EQ(listener.total_lost_, 3u);
  EXPECT_EQ(listener.ts_callbacks_, 7u);

  const auto stats = pipeline.GetStats();
  EXPECT_EQ(stats.rtp_packets_received, 3u);
  EXPECT_EQ(stats.rtp_packets_lost, 3u);
  EXPECT_EQ(stats.ts_packets_parsed, 7u);

  pipeline.SetListener(nullptr);
  pipeline.Stop();
}

TEST(MiracastPipelineTest, ReceivesRtpOverLoopbackUdpSocket) {
  MiracastPipelineConfig cfg;
  cfg.rtp_port = 0;  // Ephemeral port.
  MiracastPipeline pipeline(cfg);
  RecordingPipelineListener listener;
  pipeline.SetListener(&listener);

  ASSERT_EQ(pipeline.Start(), OK);
  const uint16_t port = pipeline.local_rtp_port();
  ASSERT_GT(port, 0);

  int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_GE(fd, 0);

  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(port);
  ::inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);

  // Send a burst of 50 UDP RTP packets back-to-back to verify EPOLLET drains
  // every queued datagram without stalling.
  constexpr size_t kBurstPackets = 50;
  constexpr size_t kTsPerPacket = 4;
  for (size_t i = 0; i < kBurstPackets; ++i) {
    auto pkt = BuildRtpMp2tPacket(static_cast<uint16_t>(100 + i), kTsPerPacket);
    ssize_t sent =
        ::sendto(fd, pkt.data(), pkt.size(), 0,
                 reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    ASSERT_EQ(sent, static_cast<ssize_t>(pkt.size()));
  }
  ::close(fd);

  ASSERT_TRUE(listener.WaitForTsCallbacks(kBurstPackets * kTsPerPacket));
  const auto stats = pipeline.GetStats();
  EXPECT_EQ(stats.rtp_packets_received, kBurstPackets);
  EXPECT_EQ(stats.rtp_packets_lost, 0u);
  EXPECT_EQ(stats.ts_packets_parsed, kBurstPackets * kTsPerPacket);

  pipeline.SetListener(nullptr);
  pipeline.Stop();
  EXPECT_FALSE(pipeline.IsRunning());
}

}  // namespace
}  // namespace miracast
}  // namespace cast
}  // namespace ave
