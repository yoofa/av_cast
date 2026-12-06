/*
 * mirror_packet.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_AIRPLAY_VIDEO_MIRROR_PACKET_H_
#define AV_CAST_AIRPLAY_VIDEO_MIRROR_PACKET_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "av_cast/airplay/auth/airplay_crypto.h"
#include "base/errors.h"
#include "media/codec/codec_id.h"

namespace ave {
namespace cast {
namespace airplay {

constexpr size_t kMirrorHeaderSize = 128;
constexpr uint32_t kMaxMirrorPayloadSize = 16U * 1024U * 1024U;

enum class MirrorPayloadType : uint8_t {
  kVideoData = 0x00,
  kCodecConfig = 0x01,
  kHeartbeat = 0x02,
  kStreamingReport = 0x05,
  kUnknown = 0xFF,
};

struct MirrorPacketHeader {
  uint32_t payload_size = 0;
  MirrorPayloadType payload_type = MirrorPayloadType::kUnknown;
  uint8_t raw_type = 0;
  uint8_t subtype = 0;
  uint8_t option_flags = 0;
  uint8_t option_flags2 = 0;
  uint64_t ntp_timestamp_raw = 0;
  uint16_t width_source = 0;
  uint16_t height_source = 0;
  uint16_t x_offset = 0;
  uint16_t y_offset = 0;
  uint16_t width = 0;
  uint16_t height = 0;

  static bool Parse(const uint8_t* data, size_t size, MirrorPacketHeader* out);
};

struct MirrorCodecConfig {
  media::CodecId codec_id = media::CodecId::AVE_CODEC_ID_H264;
  uint16_t width = 0;
  uint16_t height = 0;
  uint16_t width_source = 0;
  uint16_t height_source = 0;
  std::vector<uint8_t> annexb_csd;
};

struct MirrorVideoFrame {
  media::CodecId codec_id = media::CodecId::AVE_CODEC_ID_H264;
  std::vector<uint8_t> data;
  uint64_t ntp_timestamp_raw = 0;
  bool is_keyframe = false;
  bool valid = true;
  size_t nal_count = 0;
};

// Stateful incremental parser for the AirPlay Screen Mirroring TCP byte stream.
// Handles arbitrary TCP fragmentation, 128-byte packet headers, continuous
// AES-128-CTR decryption of VCL payloads, AVCC/HVCC to Annex-B conversion,
// H.264/H.265 codec configuration extraction, and pause/resume signaling.
class MirrorPacketParser {
 public:
  struct Callbacks {
    std::function<void(const MirrorCodecConfig&)> on_codec_config;
    std::function<void(MirrorVideoFrame)> on_video_frame;
    std::function<void()> on_video_paused;
    std::function<void()> on_video_resumed;
    std::function<void()> on_heartbeat;
  };

  MirrorPacketParser(const Aes128Key& aes_key,
                     const Aes128Key& aes_iv,
                     Callbacks callbacks);
  ~MirrorPacketParser() = default;

  MirrorPacketParser(const MirrorPacketParser&) = delete;
  MirrorPacketParser& operator=(const MirrorPacketParser&) = delete;

  status_t Init();
  status_t Feed(const uint8_t* data, size_t size);
  void Reset();

 private:
  status_t HandlePacket(const MirrorPacketHeader& header,
                        const uint8_t* payload,
                        size_t payload_size);
  status_t HandleVideoData(const MirrorPacketHeader& header,
                           const uint8_t* payload,
                           size_t payload_size);
  status_t HandleCodecConfig(const MirrorPacketHeader& header,
                             const uint8_t* payload,
                             size_t payload_size);

  Aes128Key aes_key_{};
  Aes128Key aes_iv_{};
  Aes128CtrCipher cipher_;
  Callbacks callbacks_;

  std::vector<uint8_t> buffer_;
  size_t read_pos_ = 0;
  bool have_header_ = false;
  MirrorPacketHeader current_header_{};

  media::CodecId codec_id_ = media::CodecId::AVE_CODEC_ID_NONE;
  std::vector<uint8_t> pending_csd_;
  uint64_t pending_csd_ntp_ = 0;
  bool video_paused_ = false;
};

}  // namespace airplay
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_AIRPLAY_VIDEO_MIRROR_PACKET_H_
