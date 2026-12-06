/*
 * mirror_packet_parser_test.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/airplay/video/mirror_packet.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include "av_cast/airplay/auth/airplay_crypto.h"
#include "test/gtest.h"

namespace ave {
namespace cast {
namespace airplay {
namespace {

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

std::vector<uint8_t> BuildHeader(uint32_t payload_size,
                                 uint8_t type,
                                 uint8_t subtype,
                                 uint8_t opt,
                                 uint64_t ntp_raw,
                                 float width = 0.0f,
                                 float height = 0.0f) {
  std::vector<uint8_t> hdr(kMirrorHeaderSize, 0);
  WriteLe32(hdr.data(), payload_size);
  hdr[4] = type;
  hdr[5] = subtype;
  hdr[6] = opt;
  hdr[7] = (type == 0x01) ? 0x01 : 0x00;
  WriteLe64(hdr.data() + 8, ntp_raw);
  if (width > 0.0f && height > 0.0f) {
    WriteLeFloat(hdr.data() + 16, width);
    WriteLeFloat(hdr.data() + 20, height);
    WriteLeFloat(hdr.data() + 56, width);
    WriteLeFloat(hdr.data() + 60, height);
  }
  return hdr;
}

TEST(MirrorPacketParserTest, FragmentedH264StreamAndPauseResume) {
  const Aes128Key key = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  const Aes128Key iv = {16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1};

  Aes128CtrCipher sender_cipher;
  ASSERT_EQ(sender_cipher.Init(key, iv), OK);

  std::vector<MirrorCodecConfig> configs;
  std::vector<MirrorVideoFrame> frames;
  int pause_count = 0;
  int resume_count = 0;
  int heartbeat_count = 0;

  MirrorPacketParser::Callbacks cbs;
  cbs.on_codec_config = [&](const MirrorCodecConfig& c) {
    configs.push_back(c);
  };
  cbs.on_video_frame = [&](MirrorVideoFrame f) {
    frames.push_back(std::move(f));
  };
  cbs.on_video_paused = [&]() { ++pause_count; };
  cbs.on_video_resumed = [&]() { ++resume_count; };
  cbs.on_heartbeat = [&]() { ++heartbeat_count; };

  MirrorPacketParser parser(key, iv, std::move(cbs));
  ASSERT_EQ(parser.Init(), OK);

  // Build H.264 avcC payload with SPS + PPS.
  const std::vector<uint8_t> sps = {0x67, 0x42, 0xC0, 0x1E, 0x9A};
  const std::vector<uint8_t> pps = {0x68, 0xCE, 0x3C, 0x80};
  std::vector<uint8_t> avcc = {0x01, 0x42, 0xC0, 0x1E, 0xFF, 0xE1, 0x00, 0x00};
  WriteBe16(avcc.data() + 6, static_cast<uint16_t>(sps.size()));
  avcc.insert(avcc.end(), sps.begin(), sps.end());
  avcc.push_back(0x01);
  const size_t pps_len_pos = avcc.size();
  avcc.push_back(0);
  avcc.push_back(0);
  WriteBe16(avcc.data() + pps_len_pos, static_cast<uint16_t>(pps.size()));
  avcc.insert(avcc.end(), pps.begin(), pps.end());

  const uint64_t ts1 = 0x0000010000000000ULL;
  std::vector<uint8_t> stream;

  // 1. Codec config packet (0x01, active 0x16)
  auto hdr1 = BuildHeader(static_cast<uint32_t>(avcc.size()), 0x01, 0x00, 0x16,
                          ts1, 1280.0f, 720.0f);
  stream.insert(stream.end(), hdr1.begin(), hdr1.end());
  stream.insert(stream.end(), avcc.begin(), avcc.end());

  // 2. Encrypted IDR frame (two NALs: SEI + IDR, AVCC length-prefixed)
  const std::vector<uint8_t> sei_nal = {0x06, 0x05, 0x01, 0xAA};
  const std::vector<uint8_t> idr_nal = {0x65, 0x88, 0x84, 0x21, 0xFF, 0x00};
  std::vector<uint8_t> avcc_frame;
  avcc_frame.resize(4);
  WriteBe32(avcc_frame.data(), static_cast<uint32_t>(sei_nal.size()));
  avcc_frame.insert(avcc_frame.end(), sei_nal.begin(), sei_nal.end());
  const size_t idr_len_off = avcc_frame.size();
  avcc_frame.resize(idr_len_off + 4);
  WriteBe32(avcc_frame.data() + idr_len_off,
            static_cast<uint32_t>(idr_nal.size()));
  avcc_frame.insert(avcc_frame.end(), idr_nal.begin(), idr_nal.end());

  std::vector<uint8_t> enc_frame(avcc_frame.size());
  ASSERT_EQ(sender_cipher.Process(avcc_frame.data(), enc_frame.data(),
                                  avcc_frame.size()),
            OK);
  auto hdr2 = BuildHeader(static_cast<uint32_t>(enc_frame.size()), 0x00, 0x10,
                          0x00, ts1);
  stream.insert(stream.end(), hdr2.begin(), hdr2.end());
  stream.insert(stream.end(), enc_frame.begin(), enc_frame.end());

  // 3. Heartbeat packet (0x02)
  auto hdr3 = BuildHeader(0, 0x02, 0x00, 0x1e, ts1 + 100);
  stream.insert(stream.end(), hdr3.begin(), hdr3.end());

  // 4. Pause & Resume codec config packets
  auto hdr_pause = BuildHeader(static_cast<uint32_t>(avcc.size()), 0x01, 0x00,
                               0x56, ts1 + 200, 1280.0f, 720.0f);
  stream.insert(stream.end(), hdr_pause.begin(), hdr_pause.end());
  stream.insert(stream.end(), avcc.begin(), avcc.end());

  auto hdr_resume = BuildHeader(static_cast<uint32_t>(avcc.size()), 0x01, 0x00,
                                0x16, ts1 + 300, 1280.0f, 720.0f);
  stream.insert(stream.end(), hdr_resume.begin(), hdr_resume.end());
  stream.insert(stream.end(), avcc.begin(), avcc.end());

  // Feed in tiny 7-byte chunks to verify arbitrary TCP fragmentation handling.
  for (size_t pos = 0; pos < stream.size(); pos += 7) {
    const size_t chunk = std::min<size_t>(7, stream.size() - pos);
    ASSERT_EQ(parser.Feed(stream.data() + pos, chunk), OK);
  }

  ASSERT_EQ(configs.size(), 3U);
  EXPECT_EQ(configs[0].codec_id, media::CodecId::AVE_CODEC_ID_H264);
  EXPECT_EQ(configs[0].width, 1280);
  EXPECT_EQ(configs[0].height, 720);

  ASSERT_EQ(frames.size(), 1U);
  EXPECT_TRUE(frames[0].valid);
  EXPECT_TRUE(frames[0].is_keyframe);
  // Prepended SPS + PPS + SEI + IDR = 4 NAL units.
  EXPECT_EQ(frames[0].nal_count, 4U);
  // Starts with Annex-B SPS.
  ASSERT_GE(frames[0].data.size(), 4U + sps.size());
  EXPECT_EQ(frames[0].data[0], 0x00);
  EXPECT_EQ(frames[0].data[1], 0x00);
  EXPECT_EQ(frames[0].data[2], 0x00);
  EXPECT_EQ(frames[0].data[3], 0x01);
  EXPECT_EQ(std::memcmp(frames[0].data.data() + 4, sps.data(), sps.size()), 0);

  EXPECT_EQ(heartbeat_count, 1);
  EXPECT_EQ(pause_count, 1);
  EXPECT_EQ(resume_count, 1);
}

TEST(MirrorPacketParserTest, HevcHvc1Extraction) {
  const Aes128Key key{};
  const Aes128Key iv{};

  std::vector<MirrorCodecConfig> configs;
  MirrorPacketParser::Callbacks cbs;
  cbs.on_codec_config = [&](const MirrorCodecConfig& c) {
    configs.push_back(c);
  };

  MirrorPacketParser parser(key, iv, std::move(cbs));
  ASSERT_EQ(parser.Init(), OK);

  // Build hvc1 sample description with VPS/SPS/PPS at offset 0x75.
  const std::vector<uint8_t> vps = {0x40, 0x01, 0x0C, 0x01};
  const std::vector<uint8_t> sps = {0x42, 0x01, 0x01, 0x01, 0x60};
  const std::vector<uint8_t> pps = {0x44, 0x01, 0xC1};
  std::vector<uint8_t> hvc1(0x75, 0);
  hvc1[4] = 'h';
  hvc1[5] = 'v';
  hvc1[6] = 'c';
  hvc1[7] = '1';

  auto append_ps = [&](uint8_t tag, const std::vector<uint8_t>& ps) {
    hvc1.push_back(tag);
    hvc1.push_back(0x00);
    hvc1.push_back(0x01);
    hvc1.push_back(static_cast<uint8_t>((ps.size() >> 8U) & 0xFFU));
    hvc1.push_back(static_cast<uint8_t>(ps.size() & 0xFFU));
    hvc1.insert(hvc1.end(), ps.begin(), ps.end());
  };
  append_ps(0xa0, vps);
  append_ps(0xa1, sps);
  append_ps(0xa2, pps);

  auto hdr = BuildHeader(static_cast<uint32_t>(hvc1.size()), 0x01, 0x00, 0x1e,
                         12345, 3840.0f, 2160.0f);
  ASSERT_EQ(parser.Feed(hdr.data(), hdr.size()), OK);
  ASSERT_EQ(parser.Feed(hvc1.data(), hvc1.size()), OK);

  ASSERT_EQ(configs.size(), 1U);
  EXPECT_EQ(configs[0].codec_id, media::CodecId::AVE_CODEC_ID_HEVC);
  EXPECT_EQ(configs[0].width, 3840);
  EXPECT_EQ(configs[0].height, 2160);
  EXPECT_EQ(configs[0].annexb_csd.size(),
            12U + vps.size() + sps.size() + pps.size());
}

}  // namespace
}  // namespace airplay
}  // namespace cast
}  // namespace ave
