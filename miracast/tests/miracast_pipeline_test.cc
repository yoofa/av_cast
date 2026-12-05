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

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "av_cast/miracast/miracast_sink.h"
#include "media/audio/audio_device.h"
#include "media/audio/audio_track.h"
#include "media/codec/codec.h"
#include "media/codec/codec_buffer.h"
#include "media/codec/codec_factory.h"
#include "media/video/video_render.h"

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

std::array<uint8_t, 188> MakeTsPacket(uint16_t pid,
                                      uint8_t cc,
                                      bool pusi,
                                      const std::vector<uint8_t>& payload) {
  std::array<uint8_t, 188> ts{};
  ts.fill(0xFF);
  ts[0] = 0x47;
  ts[1] = static_cast<uint8_t>((pusi ? 0x40 : 0x00) | ((pid >> 8) & 0x1F));
  ts[2] = static_cast<uint8_t>(pid & 0xFF);

  const size_t max_payload = 184;
  if (payload.size() < max_payload) {
    // Use adaptation field stuffing so PES payload length is exact.
    ts[3] = static_cast<uint8_t>(0x30 | (cc & 0x0F));
    const size_t stuff = max_payload - payload.size();
    ts[4] = static_cast<uint8_t>(stuff - 1);
    if (stuff > 1) {
      ts[5] = 0x00;  // adaptation flags
    }
    const size_t data_offset = 4 + stuff;
    std::memcpy(ts.data() + data_offset, payload.data(), payload.size());
  } else {
    ts[3] = static_cast<uint8_t>(0x10 | (cc & 0x0F));
    std::memcpy(ts.data() + 4, payload.data(), max_payload);
  }
  return ts;
}

std::array<uint8_t, 188> MakePatPacket(uint8_t cc) {
  // Pointer field (0x00) + PAT section mapping program 1 -> PMT PID 0x0100.
  const std::vector<uint8_t> pat = {
      0x00,                   // pointer_field
      0x00,                   // table_id = PAT
      0xB0, 0x0D,             // section_syntax_indicator=1, section_length=13
      0x00, 0x01,             // transport_stream_id=1
      0xC1,                   // version=0, current_next=1
      0x00, 0x00,             // section_number=0, last_section_number=0
      0x00, 0x01,             // program_number=1
      0xE1, 0x00,             // PMT PID = 0x0100
      0x00, 0x00, 0x00, 0x00  // CRC32 (not checked by TSParser)
  };
  return MakeTsPacket(0x0000, cc, /*pusi=*/true, pat);
}

std::array<uint8_t, 188> MakePmtPacket(uint8_t cc) {
  // Pointer field + PMT with H.264 (0x1B) on PID 0x1011 and AAC (0x0F) on
  // PID 0x1100.
  const std::vector<uint8_t> pmt = {
      0x00,        // pointer_field
      0x02,        // table_id = PMT
      0xB0, 0x17,  // section_length = 23 (9 header + 5 video + 5 audio + 4 CRC)
      0x00, 0x01,  // program_number=1
      0xC1,        // version=0, current_next=1
      0x00, 0x00,  // section_number=0, last_section_number=0
      0xF0, 0x11,  // PCR PID = 0x1011
      0xF0, 0x00,  // program_info_length = 0
      0x1B, 0xF0, 0x11, 0xF0, 0x00,  // H.264 video PID 0x1011
      0x0F, 0xF1, 0x00, 0xF0, 0x00,  // AAC ADTS audio PID 0x1100
      0x00, 0x00, 0x00, 0x00         // CRC32
  };
  return MakeTsPacket(0x0100, cc, /*pusi=*/true, pmt);
}

std::vector<uint8_t> WrapPes(uint8_t stream_id,
                             uint64_t pts_90k,
                             const std::vector<uint8_t>& es_data) {
  std::vector<uint8_t> pes;
  pes.push_back(0x00);
  pes.push_back(0x00);
  pes.push_back(0x01);
  pes.push_back(stream_id);
  const size_t pes_len = 8 + es_data.size();
  pes.push_back(static_cast<uint8_t>((pes_len >> 8) & 0xFF));
  pes.push_back(static_cast<uint8_t>(pes_len & 0xFF));
  pes.push_back(0x80);  // MPEG-2 PES flags
  pes.push_back(0x80);  // PTS_DTS_flags = 10 (PTS only)
  pes.push_back(0x05);  // PES_header_data_length = 5
  pes.push_back(static_cast<uint8_t>(0x21 | (((pts_90k >> 30) & 0x07) << 1)));
  pes.push_back(static_cast<uint8_t>((pts_90k >> 22) & 0xFF));
  pes.push_back(static_cast<uint8_t>(0x01 | (((pts_90k >> 15) & 0x7F) << 1)));
  pes.push_back(static_cast<uint8_t>((pts_90k >> 7) & 0xFF));
  pes.push_back(static_cast<uint8_t>(0x01 | ((pts_90k & 0x7F) << 1)));
  pes.insert(pes.end(), es_data.begin(), es_data.end());
  return pes;
}

std::vector<uint8_t> BuildAdtsAacFrame(
    const std::vector<uint8_t>& raw_payload) {
  // Valid 7-byte ADTS header: MPEG-4, AAC-LC (profile=1), 48kHz (idx=3),
  // 2ch (cfg=2), protection_absent=1.
  const size_t frame_len = 7 + raw_payload.size();
  std::vector<uint8_t> adts(7);
  adts[0] = 0xFF;
  adts[1] = 0xF1;  // sync + MPEG-4 + layer 0 + protection_absent=1
  adts[2] = static_cast<uint8_t>((1 << 6) | (3 << 2) | (2 >> 2));
  adts[3] =
      static_cast<uint8_t>(((2 & 0x03) << 6) | ((frame_len >> 11) & 0x03));
  adts[4] = static_cast<uint8_t>((frame_len >> 3) & 0xFF);
  adts[5] = static_cast<uint8_t>(((frame_len & 0x07) << 5) | 0x1F);
  adts[6] = 0xFC;
  adts.insert(adts.end(), raw_payload.begin(), raw_payload.end());
  return adts;
}

class RecordingPipelineListener final : public MiracastPipeline::Listener {
 public:
  void OnPacketLoss(uint32_t lost_packets) override {
    std::scoped_lock lock(mu_);
    total_lost_ += lost_packets;
    loss_events_ += 1;
    cv_.notify_all();
  }

  void OnTsPacket(const uint8_t* /*ts_packet*/, size_t size) override {
    std::scoped_lock lock(mu_);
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

class RecordingVideoRender final : public media::VideoRender {
 public:
  void OnFrame(const std::shared_ptr<media::MediaFrame>& frame) override {
    std::scoped_lock lock(mu_);
    frames_.push_back(frame);
    cv_.notify_all();
  }

  bool WaitForFrames(size_t target, int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                        [&]() { return frames_.size() >= target; });
  }

  std::mutex mu_;
  std::condition_variable cv_;
  std::vector<std::shared_ptr<media::MediaFrame>> frames_;
};

class FakeAudioTrack final : public media::AudioTrack {
 public:
  bool ready() const override { return opened_; }
  ssize_t bufferSize() const override { return 4096; }
  ssize_t frameCount() const override { return 1024; }
  ssize_t channelCount() const override {
    return media::ChannelLayoutToChannelCount(config_.channel_layout);
  }
  ssize_t frameSize() const override { return channelCount() * 2; }
  uint32_t sampleRate() const override { return config_.sample_rate; }
  uint32_t latency() const override { return 10; }
  float msecsPerFrame() const override { return 1.0f; }
  status_t GetTimestamp(media::AudioTimestamp* /*ts*/) const override {
    return INVALID_OPERATION;
  }
  int64_t GetBufferDurationInUs() const override { return 0; }

  status_t Open(media::audio_config_t config,
                AudioCallback /*cb*/,
                void* /*cookie*/) override {
    std::scoped_lock lock(mu_);
    config_ = config;
    opened_ = true;
    return OK;
  }

  ssize_t Write(const void* buffer, size_t size, bool /*blocking*/) override {
    std::scoped_lock lock(mu_);
    const auto* bytes = static_cast<const uint8_t*>(buffer);
    written_pcm_.insert(written_pcm_.end(), bytes, bytes + size);
    cv_.notify_all();
    return static_cast<ssize_t>(size);
  }

  status_t Start() override {
    std::scoped_lock lock(mu_);
    started_ = true;
    return OK;
  }

  void Stop() override {
    std::scoped_lock lock(mu_);
    stopped_ = true;
  }

  void Flush() override {}
  void Pause() override {}

  void Close() override {
    std::scoped_lock lock(mu_);
    closed_ = true;
    opened_ = false;
  }

  bool WaitForBytes(size_t target, int timeout_ms = 2000) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                        [&]() { return written_pcm_.size() >= target; });
  }

  mutable std::mutex mu_;
  std::condition_variable cv_;
  media::audio_config_t config_{};
  bool opened_ = false;
  bool started_ = false;
  bool stopped_ = false;
  bool closed_ = false;
  std::vector<uint8_t> written_pcm_;
};

class FakeAudioDevice final : public media::AudioDevice {
 public:
  explicit FakeAudioDevice(std::shared_ptr<FakeAudioTrack> track)
      : track_(std::move(track)) {}

  status_t Init() override { return OK; }
  std::shared_ptr<media::AudioTrack> CreateAudioTrack() override {
    return track_;
  }
  std::shared_ptr<media::AudioRecord> CreateAudioRecord() override {
    return nullptr;
  }
  std::shared_ptr<media::AudioLoopback> CreateAudioLoopback() override {
    return nullptr;
  }
  std::vector<std::pair<int, media::AudioDeviceInfo>> GetSupportedAudioDevices()
      override {
    return {};
  }
  status_t SetAudioInputDevice(int /*device_id*/) override { return OK; }
  status_t SetAudioOutputDevice(int /*device_id*/) override { return OK; }

 private:
  std::shared_ptr<FakeAudioTrack> track_;
};

class FakeDecoderCodec final : public media::Codec {
 public:
  explicit FakeDecoderCodec(media::MediaType media_type)
      : media_type_(media_type),
        input_buf_(std::make_shared<media::CodecBuffer>(4096)),
        output_buf_(std::make_shared<media::CodecBuffer>(4096)) {}

  status_t Configure(
      const std::shared_ptr<media::CodecConfig>& config) override {
    std::scoped_lock lock(mu_);
    configured_ = config;
    return OK;
  }

  status_t SetCallback(media::CodecCallback* callback) override {
    std::scoped_lock lock(mu_);
    callback_ = callback;
    return OK;
  }

  status_t Start() override {
    media::CodecCallback* cb = nullptr;
    {
      std::scoped_lock lock(mu_);
      started_ = true;
      cb = callback_;
    }
    if (cb) {
      cb->OnInputBufferAvailable(0);
    }
    return OK;
  }

  status_t Stop() override {
    std::scoped_lock lock(mu_);
    stopped_ = true;
    return OK;
  }

  status_t Reset() override { return OK; }
  status_t Flush() override { return OK; }

  status_t Release() override {
    std::scoped_lock lock(mu_);
    released_ = true;
    callback_ = nullptr;
    return OK;
  }

  status_t GetInputBuffer(
      size_t index,
      std::shared_ptr<media::CodecBuffer>& buffer) override {
    if (index != 0) {
      return BAD_VALUE;
    }
    buffer = input_buf_;
    return OK;
  }

  status_t GetOutputBuffer(
      size_t index,
      std::shared_ptr<media::CodecBuffer>& buffer) override {
    if (index != 0) {
      return BAD_VALUE;
    }
    buffer = output_buf_;
    return OK;
  }

  ssize_t DequeueInputBuffer(int64_t /*timeout_ms*/) override { return 0; }
  ssize_t DequeueOutputBuffer(int64_t /*timeout_ms*/) override { return 0; }

  status_t QueueInputBuffer(size_t /*index*/) override {
    media::CodecCallback* cb = nullptr;
    {
      std::scoped_lock lock(mu_);
      received_inputs_.emplace_back(input_buf_->data(),
                                    input_buf_->data() + input_buf_->size());
      if (media_type_ == media::MediaType::VIDEO) {
        // Produce a synthetic 4x2 YUV420P decoded video frame (12 bytes).
        constexpr size_t kYuvSize = 12;
        output_buf_->EnsureCapacity(kYuvSize, false);
        std::memset(output_buf_->base(), 0x5A, kYuvSize);
        output_buf_->SetRange(0, kYuvSize);
        auto meta = media::MediaMeta::CreatePtr(
            media::MediaType::VIDEO, media::MediaMeta::FormatType::kSample);
        meta->SetWidth(4);
        meta->SetHeight(2);
        meta->SetStride(4);
        meta->SetPixelFormat(media::PixelFormat::AVE_PIX_FMT_YUV420P);
        if (input_buf_->format()) {
          meta->SetPts(input_buf_->format()->pts());
        }
        output_buf_->format() = std::move(meta);
      } else {
        // Produce 4 float32 samples (like FFmpeg AAC decoder) to test F32->S16.
        const std::array<float, 4> f32 = {0.5f, -0.5f, 1.5f, -1.5f};
        output_buf_->EnsureCapacity(sizeof(f32), false);
        std::memcpy(output_buf_->base(), f32.data(), sizeof(f32));
        output_buf_->SetRange(0, sizeof(f32));
        auto meta = media::MediaMeta::CreatePtr(
            media::MediaType::AUDIO, media::MediaMeta::FormatType::kSample);
        meta->SetCodec(media::CodecId::AVE_CODEC_ID_PCM_F32LE);
        meta->SetSampleRate(48000);
        meta->SetChannelLayout(media::CHANNEL_LAYOUT_STEREO);
        meta->SetBitsPerSample(32);
        output_buf_->format() = std::move(meta);
      }
      cb = callback_;
    }
    if (cb) {
      cb->OnOutputBufferAvailable(0);
    }
    return OK;
  }

  status_t ReleaseOutputBuffer(size_t /*index*/, bool render) override {
    media::CodecCallback* cb = nullptr;
    {
      std::scoped_lock lock(mu_);
      release_count_ += 1;
      if (render) {
        render_true_count_ += 1;
      }
      cb = callback_;
    }
    if (cb) {
      cb->OnInputBufferAvailable(0);
    }
    return OK;
  }

  std::mutex mu_;
  media::MediaType media_type_;
  std::shared_ptr<media::CodecBuffer> input_buf_;
  std::shared_ptr<media::CodecBuffer> output_buf_;
  std::shared_ptr<media::CodecConfig> configured_;
  media::CodecCallback* callback_ = nullptr;
  std::vector<std::vector<uint8_t>> received_inputs_;
  bool started_ = false;
  bool stopped_ = false;
  bool released_ = false;
  int release_count_ = 0;
  int render_true_count_ = 0;
};

class FakeCodecFactory final : public media::CodecFactory {
 public:
  std::vector<media::CodecInfo> GetSupportedCodecs() override { return {}; }

  std::shared_ptr<media::Codec> CreateCodec(
      const media::CodecConfig& config) override {
    std::scoped_lock lock(mu_);
    auto codec = std::make_shared<FakeDecoderCodec>(config.info.media_type);
    if (config.info.media_type == media::MediaType::VIDEO) {
      video_codec_ = codec;
    } else if (config.info.media_type == media::MediaType::AUDIO) {
      audio_codec_ = codec;
    }
    return codec;
  }

  std::string name() const override { return "fake"; }
  int16_t priority() const override { return 0; }

  std::mutex mu_;
  std::shared_ptr<FakeDecoderCodec> video_codec_;
  std::shared_ptr<FakeDecoderCodec> audio_codec_;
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

TEST(MiracastPipelineTest, DecodeAndPlaybackVideoAndAudioFreerun) {
  auto codec_factory = std::make_shared<FakeCodecFactory>();
  auto video_render = std::make_shared<RecordingVideoRender>();
  auto audio_track = std::make_shared<FakeAudioTrack>();
  auto audio_device = std::make_shared<FakeAudioDevice>(audio_track);

  MiracastPipelineConfig cfg;
  cfg.rtp_port = 0;
  cfg.codec_factory = codec_factory;
  cfg.video_render = video_render;
  cfg.audio_device = audio_device;
  cfg.freerun = true;

  MiracastPipeline pipeline(cfg);
  EXPECT_TRUE(pipeline.freerun());

  // Minimal valid H.264 Baseline SPS (16x16) + PPS + IDR slice (>= 32B so
  // PES payload meets TSParser::ParsePES minimum packet length check).
  std::vector<uint8_t> h264_au1 = {
      0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x0A, 0xF8, 0x41,
      0xA2, 0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x38, 0x80, 0x00,
      0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21, 0xA0,
  };
  h264_au1.insert(h264_au1.end(), 16, 0x00);
  // Second AU triggers ESQueue to emit AU #1.
  std::vector<uint8_t> h264_au2 = {
      0x00, 0x00, 0x00, 0x01, 0x09, 0x10, 0x00,
      0x00, 0x00, 0x01, 0x61, 0x9A, 0x00, 0x01,
  };
  h264_au2.insert(h264_au2.end(), 24, 0x00);

  // ADTS AAC frames with recognizable 32-byte raw payload.
  std::vector<uint8_t> raw_aac_payload(32, 0xAB);
  raw_aac_payload[0] = 0xAA;
  raw_aac_payload[1] = 0xBB;
  raw_aac_payload[2] = 0xCC;
  raw_aac_payload[3] = 0xDD;
  const auto adts_frame = BuildAdtsAacFrame(raw_aac_payload);

  std::vector<uint8_t> ts_stream;
  auto append_ts = [&](const std::array<uint8_t, 188>& pkt) {
    ts_stream.insert(ts_stream.end(), pkt.begin(), pkt.end());
  };
  append_ts(MakePatPacket(0));
  append_ts(MakePmtPacket(0));
  // Send 3 video PES packets & 3 audio PES packets:
  // TSParser flushes PES #N when PES #(N+1)'s PUSI arrives, and ESQueue emits
  // H.264 AU #1 once AU #2's AUD/slice arrives.
  append_ts(MakeTsPacket(0x1011, 0, true, WrapPes(0xE0, 9000, h264_au1)));
  append_ts(MakeTsPacket(0x1011, 1, true, WrapPes(0xE0, 12000, h264_au2)));
  append_ts(MakeTsPacket(0x1011, 2, true, WrapPes(0xE0, 15000, h264_au2)));
  append_ts(MakeTsPacket(0x1100, 0, true, WrapPes(0xC0, 9000, adts_frame)));
  append_ts(MakeTsPacket(0x1100, 1, true, WrapPes(0xC0, 10920, adts_frame)));
  append_ts(MakeTsPacket(0x1100, 2, true, WrapPes(0xC0, 12840, adts_frame)));

  ASSERT_EQ(pipeline.FeedRtpPacket(ts_stream.data(), ts_stream.size()), OK);

  ASSERT_TRUE(video_render->WaitForFrames(1));
  ASSERT_TRUE(audio_track->WaitForBytes(4 * sizeof(int16_t)));

  // Verify video codec config and rendered frame.
  {
    std::scoped_lock lock(codec_factory->mu_);
    ASSERT_NE(codec_factory->video_codec_, nullptr);
    std::scoped_lock vlock(codec_factory->video_codec_->mu_);
    ASSERT_NE(codec_factory->video_codec_->configured_, nullptr);
    EXPECT_EQ(codec_factory->video_codec_->configured_->codec_id,
              media::CodecId::AVE_CODEC_ID_H264);
    EXPECT_EQ(codec_factory->video_codec_->configured_->video_render,
              video_render);
    EXPECT_GE(codec_factory->video_codec_->render_true_count_, 1);
  }
  {
    std::scoped_lock lock(video_render->mu_);
    ASSERT_GE(video_render->frames_.size(), 1u);
    EXPECT_EQ(video_render->frames_[0]->meta()->width(), 4);
    EXPECT_EQ(video_render->frames_[0]->meta()->height(), 2);
    EXPECT_EQ(video_render->frames_[0]->size(), 12u);
  }

  // Verify audio codec config, ADTS header stripping, and F32->S16 conversion.
  {
    std::scoped_lock lock(codec_factory->mu_);
    ASSERT_NE(codec_factory->audio_codec_, nullptr);
    std::scoped_lock alock(codec_factory->audio_codec_->mu_);
    ASSERT_NE(codec_factory->audio_codec_->configured_, nullptr);
    EXPECT_EQ(codec_factory->audio_codec_->configured_->codec_id,
              media::CodecId::AVE_CODEC_ID_AAC);
    ASSERT_GE(codec_factory->audio_codec_->received_inputs_.size(), 1u);
    EXPECT_EQ(codec_factory->audio_codec_->received_inputs_[0],
              raw_aac_payload);
  }
  {
    std::scoped_lock lock(audio_track->mu_);
    EXPECT_TRUE(audio_track->opened_);
    EXPECT_TRUE(audio_track->started_);
    EXPECT_EQ(audio_track->config_.sample_rate, 48000u);
    EXPECT_EQ(audio_track->config_.channel_layout,
              media::CHANNEL_LAYOUT_STEREO);
    EXPECT_EQ(audio_track->config_.format, media::AUDIO_FORMAT_PCM_16_BIT);
    ASSERT_GE(audio_track->written_pcm_.size(), 4 * sizeof(int16_t));
    std::array<int16_t, 4> pcm{};
    std::memcpy(pcm.data(), audio_track->written_pcm_.data(), sizeof(pcm));
    EXPECT_NEAR(pcm[0], 16384, 1);
    EXPECT_NEAR(pcm[1], -16384, 1);
    EXPECT_EQ(pcm[2], 32767);
    EXPECT_EQ(pcm[3], -32767);
  }

  const auto stats = pipeline.GetStats();
  EXPECT_GE(stats.video_frames_demuxed, 1u);
  EXPECT_GE(stats.video_frames_decoded, 1u);
  EXPECT_GE(stats.video_frames_rendered, 1u);
  EXPECT_GE(stats.audio_frames_demuxed, 1u);
  EXPECT_GE(stats.audio_frames_decoded, 1u);
  EXPECT_GE(stats.audio_frames_played, 1u);

  pipeline.Stop();

  // Verify clean teardown of codecs and AudioTrack.
  {
    std::scoped_lock lock(codec_factory->mu_);
    EXPECT_TRUE(codec_factory->video_codec_->stopped_);
    EXPECT_TRUE(codec_factory->video_codec_->released_);
    EXPECT_TRUE(codec_factory->audio_codec_->stopped_);
    EXPECT_TRUE(codec_factory->audio_codec_->released_);
  }
  {
    std::scoped_lock lock(audio_track->mu_);
    EXPECT_TRUE(audio_track->stopped_);
    EXPECT_TRUE(audio_track->closed_);
  }
}

TEST(MiracastPipelineTest, MiracastSinkMediaInjectionAndFreerunToggle) {
  MiracastConfig cfg;
  EXPECT_TRUE(cfg.freerun);
  cfg.codec_factory = std::make_shared<FakeCodecFactory>();
  cfg.video_render = std::make_shared<RecordingVideoRender>();
  cfg.audio_device =
      std::make_shared<FakeAudioDevice>(std::make_shared<FakeAudioTrack>());

  MiracastSink sink(cfg);
  EXPECT_TRUE(sink.freerun());

  sink.SetFreerun(false);
  EXPECT_FALSE(sink.freerun());
  sink.SetFreerun(true);
  EXPECT_TRUE(sink.freerun());

  sink.SetVideoRender(nullptr);
  sink.SetAudioDevice(nullptr);
  sink.SetCodecFactory(nullptr);
}

TEST(MiracastPipelineTest, ReplaysCachedGopWhenVideoRenderAttachesLate) {
  auto codec_factory = std::make_shared<FakeCodecFactory>();

  MiracastPipelineConfig cfg;
  cfg.rtp_port = 0;
  cfg.codec_factory = codec_factory;
  cfg.video_render = nullptr;
  cfg.freerun = true;

  MiracastPipeline pipeline(cfg);

  // Minimal valid H.264 Baseline SPS (16x16) + PPS + IDR slice.
  std::vector<uint8_t> h264_idr = {
      0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x0A, 0xF8, 0x41,
      0xA2, 0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x38, 0x80, 0x00,
      0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21, 0xA0,
  };
  h264_idr.insert(h264_idr.end(), 16, 0x00);
  // Follow-up P-slice AU triggers ESQueue to emit the IDR AU.
  std::vector<uint8_t> h264_p = {
      0x00, 0x00, 0x00, 0x01, 0x09, 0x10, 0x00,
      0x00, 0x00, 0x01, 0x61, 0x9A, 0x00, 0x01,
  };
  h264_p.insert(h264_p.end(), 24, 0x00);

  std::vector<uint8_t> ts_stream;
  auto append_ts = [&](const std::array<uint8_t, 188>& pkt) {
    ts_stream.insert(ts_stream.end(), pkt.begin(), pkt.end());
  };
  append_ts(MakePatPacket(0));
  append_ts(MakePmtPacket(0));
  append_ts(MakeTsPacket(0x1011, 0, true, WrapPes(0xE0, 9000, h264_idr)));
  append_ts(MakeTsPacket(0x1011, 1, true, WrapPes(0xE0, 12000, h264_p)));
  append_ts(MakeTsPacket(0x1011, 2, true, WrapPes(0xE0, 15000, h264_p)));

  ASSERT_EQ(pipeline.FeedRtpPacket(ts_stream.data(), ts_stream.size()), OK);

  // Wait until at least 1 video AU has been demuxed while no surface is bound.
  for (int i = 0; i < 50; ++i) {
    if (pipeline.GetStats().video_frames_demuxed >= 1u) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_GE(pipeline.GetStats().video_frames_demuxed, 1u);

  // Decoder must not have been spun up before a VideoRender is attached.
  {
    std::scoped_lock lock(codec_factory->mu_);
    EXPECT_EQ(codec_factory->video_codec_, nullptr);
  }

  // Now attach the VideoRender without feeding any additional packets; the
  // cached IDR GOP must replay and render immediately.
  auto video_render = std::make_shared<RecordingVideoRender>();
  pipeline.SetVideoRender(video_render);
  ASSERT_TRUE(video_render->WaitForFrames(1));

  // Re-attaching the identical VideoRender must be a no-op (no teardown).
  std::shared_ptr<FakeDecoderCodec> first_codec;
  {
    std::scoped_lock lock(codec_factory->mu_);
    first_codec = codec_factory->video_codec_;
  }
  ASSERT_NE(first_codec, nullptr);
  pipeline.SetVideoRender(video_render);
  {
    std::scoped_lock lock(codec_factory->mu_);
    EXPECT_EQ(codec_factory->video_codec_, first_codec);
    EXPECT_FALSE(first_codec->stopped_);
  }

  pipeline.Stop();
}

}  // namespace
}  // namespace miracast
}  // namespace cast
}  // namespace ave
