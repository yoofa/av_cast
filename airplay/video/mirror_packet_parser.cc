/*
 * mirror_packet_parser.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/airplay/video/mirror_packet.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <utility>

#include "base/logging.h"

namespace ave {
namespace cast {
namespace airplay {

namespace {

constexpr std::array<uint8_t, 4> kAnnexBStartCode = {0x00, 0x00, 0x00, 0x01};
constexpr std::array<uint8_t, 4> kHvc1Tag = {'h', 'v', 'c', '1'};
constexpr size_t kMaxCsdSize = 4096;

uint32_t ReadLe32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
         (static_cast<uint32_t>(p[2]) << 16U) |
         (static_cast<uint32_t>(p[3]) << 24U);
}

uint64_t ReadLe64(const uint8_t* p) {
  return static_cast<uint64_t>(ReadLe32(p)) |
         (static_cast<uint64_t>(ReadLe32(p + 4)) << 32U);
}

uint16_t ReadBe16(const uint8_t* p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8U) |
                               static_cast<uint16_t>(p[1]));
}

uint32_t ReadBe32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24U) |
         (static_cast<uint32_t>(p[1]) << 16U) |
         (static_cast<uint32_t>(p[2]) << 8U) | static_cast<uint32_t>(p[3]);
}

float ReadLeFloat(const uint8_t* p) {
  uint32_t bits = ReadLe32(p);
  float val = 0.0f;
  std::memcpy(&val, &bits, sizeof(val));
  return val;
}

uint16_t FloatToDim(float v) {
  if (!std::isfinite(v) || v < 0.0f) {
    return 0;
  }
  if (v > 65535.0f) {
    return 65535;
  }
  return static_cast<uint16_t>(std::lround(v));
}

bool ParseH264Avcc(const uint8_t* payload,
                   size_t payload_size,
                   std::vector<uint8_t>* out_annexb) {
  // Expected AVCDecoderConfigurationRecord layout (AirPlay / UxPlay):
  // [0..5] header (version, profile, compat, level, lenSizeMinusOne, numSPS)
  // [6..7] BE16 sps_size
  // [8 .. 8 + sps_size - 1] SPS NAL
  // [8 + sps_size] numPPS
  // [8 + sps_size + 1 .. 8 + sps_size + 2] BE16 pps_size
  // [8 + sps_size + 3 ..] PPS NAL
  if (payload_size < 11) {
    return false;
  }
  const uint16_t sps_size = ReadBe16(payload + 6);
  if (sps_size == 0 || static_cast<size_t>(sps_size) + 11 > payload_size) {
    return false;
  }
  const uint8_t* sps = payload + 8;
  const size_t pps_len_offset = 8 + static_cast<size_t>(sps_size) + 1;
  const uint16_t pps_size = ReadBe16(payload + pps_len_offset);
  if (pps_size == 0 ||
      pps_len_offset + 2 + static_cast<size_t>(pps_size) > payload_size) {
    return false;
  }
  const uint8_t* pps = payload + pps_len_offset + 2;

  const size_t total =
      4 + static_cast<size_t>(sps_size) + 4 + static_cast<size_t>(pps_size);
  if (total > kMaxCsdSize) {
    return false;
  }

  out_annexb->clear();
  out_annexb->reserve(total);
  out_annexb->insert(out_annexb->end(), kAnnexBStartCode.begin(),
                     kAnnexBStartCode.end());
  out_annexb->insert(out_annexb->end(), sps, sps + sps_size);
  out_annexb->insert(out_annexb->end(), kAnnexBStartCode.begin(),
                     kAnnexBStartCode.end());
  out_annexb->insert(out_annexb->end(), pps, pps + pps_size);
  return true;
}

bool ParseHevcAtOffset(const uint8_t* payload,
                       size_t payload_size,
                       size_t offset,
                       std::vector<uint8_t>* out_annexb) {
  auto read_param_set = [&](uint8_t expected_tag, size_t* pos,
                            const uint8_t** data_out,
                            uint16_t* size_out) -> bool {
    if (*pos + 5 > payload_size) {
      return false;
    }
    if (payload[*pos] != expected_tag || payload[*pos + 1] != 0x00 ||
        payload[*pos + 2] != 0x01) {
      return false;
    }
    const uint16_t len = ReadBe16(payload + *pos + 3);
    if (len == 0 || *pos + 5 + static_cast<size_t>(len) > payload_size) {
      return false;
    }
    *data_out = payload + *pos + 5;
    *size_out = len;
    *pos += 5 + static_cast<size_t>(len);
    return true;
  };

  size_t pos = offset;
  const uint8_t* vps = nullptr;
  const uint8_t* sps = nullptr;
  const uint8_t* pps = nullptr;
  uint16_t vps_size = 0;
  uint16_t sps_size = 0;
  uint16_t pps_size = 0;
  if (!read_param_set(0xa0, &pos, &vps, &vps_size) ||
      !read_param_set(0xa1, &pos, &sps, &sps_size) ||
      !read_param_set(0xa2, &pos, &pps, &pps_size)) {
    return false;
  }

  const size_t total = 12 + static_cast<size_t>(vps_size) +
                       static_cast<size_t>(sps_size) +
                       static_cast<size_t>(pps_size);
  if (total > kMaxCsdSize) {
    return false;
  }

  out_annexb->clear();
  out_annexb->reserve(total);
  out_annexb->insert(out_annexb->end(), kAnnexBStartCode.begin(),
                     kAnnexBStartCode.end());
  out_annexb->insert(out_annexb->end(), vps, vps + vps_size);
  out_annexb->insert(out_annexb->end(), kAnnexBStartCode.begin(),
                     kAnnexBStartCode.end());
  out_annexb->insert(out_annexb->end(), sps, sps + sps_size);
  out_annexb->insert(out_annexb->end(), kAnnexBStartCode.begin(),
                     kAnnexBStartCode.end());
  out_annexb->insert(out_annexb->end(), pps, pps + pps_size);
  return true;
}

bool ParseHevcHvc1(const uint8_t* payload,
                   size_t payload_size,
                   std::vector<uint8_t>* out_annexb) {
  // Standard AirPlay / UxPlay offset inside the hvc1 sample description box.
  if (payload_size > 0x75 &&
      ParseHevcAtOffset(payload, payload_size, 0x75, out_annexb)) {
    return true;
  }
  // Fallback scan for {0xa0, 0x00, 0x01} in case header padding varies across
  // iOS/macOS versions.
  for (size_t i = 8; i + 5 <= payload_size; ++i) {
    if (payload[i] == 0xa0 && payload[i + 1] == 0x00 &&
        payload[i + 2] == 0x01) {
      if (ParseHevcAtOffset(payload, payload_size, i, out_annexb)) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

bool MirrorPacketHeader::Parse(const uint8_t* data,
                               size_t size,
                               MirrorPacketHeader* out) {
  if (data == nullptr || out == nullptr || size < kMirrorHeaderSize) {
    return false;
  }

  MirrorPacketHeader hdr{};
  hdr.payload_size = ReadLe32(data);
  hdr.raw_type = data[4];
  hdr.subtype = data[5];
  hdr.option_flags = data[6];
  hdr.option_flags2 = data[7];
  switch (hdr.raw_type) {
    case 0x00:
      hdr.payload_type = MirrorPayloadType::kVideoData;
      break;
    case 0x01:
      hdr.payload_type = MirrorPayloadType::kCodecConfig;
      break;
    case 0x02:
      hdr.payload_type = MirrorPayloadType::kHeartbeat;
      break;
    case 0x05:
      hdr.payload_type = MirrorPayloadType::kStreamingReport;
      break;
    default:
      hdr.payload_type = MirrorPayloadType::kUnknown;
      break;
  }
  hdr.ntp_timestamp_raw = ReadLe64(data + 8);
  hdr.width_source = FloatToDim(ReadLeFloat(data + 16));
  hdr.height_source = FloatToDim(ReadLeFloat(data + 20));
  if (hdr.width_source == 0 || hdr.height_source == 0) {
    hdr.width_source = FloatToDim(ReadLeFloat(data + 40));
    hdr.height_source = FloatToDim(ReadLeFloat(data + 44));
  }
  hdr.x_offset = FloatToDim(ReadLeFloat(data + 48));
  hdr.y_offset = FloatToDim(ReadLeFloat(data + 52));
  hdr.width = FloatToDim(ReadLeFloat(data + 56));
  hdr.height = FloatToDim(ReadLeFloat(data + 60));
  if (hdr.width == 0 || hdr.height == 0) {
    hdr.width = hdr.width_source;
    hdr.height = hdr.height_source;
  }

  *out = hdr;
  return true;
}

MirrorPacketParser::MirrorPacketParser(const Aes128Key& aes_key,
                                       const Aes128Key& aes_iv,
                                       Callbacks callbacks)
    : aes_key_(aes_key), aes_iv_(aes_iv), callbacks_(std::move(callbacks)) {}

status_t MirrorPacketParser::Init() {
  return cipher_.Init(aes_key_, aes_iv_);
}

void MirrorPacketParser::Reset() {
  buffer_.clear();
  read_pos_ = 0;
  have_header_ = false;
  current_header_ = MirrorPacketHeader{};
  pending_csd_.clear();
  pending_csd_ntp_ = 0;
  video_paused_ = false;
  codec_id_ = media::CodecId::AVE_CODEC_ID_NONE;
  (void)cipher_.Init(aes_key_, aes_iv_);
}

status_t MirrorPacketParser::Feed(const uint8_t* data, size_t size) {
  if (size == 0) {
    return OK;
  }
  if (data == nullptr) {
    return BAD_VALUE;
  }

  buffer_.insert(buffer_.end(), data, data + size);

  while (true) {
    const size_t available = buffer_.size() - read_pos_;
    if (!have_header_) {
      if (available < kMirrorHeaderSize) {
        break;
      }
      if (!MirrorPacketHeader::Parse(buffer_.data() + read_pos_, available,
                                     &current_header_)) {
        return BAD_VALUE;
      }
      if (current_header_.payload_size > kMaxMirrorPayloadSize) {
        AVE_LOG(LS_ERROR) << "AirPlay mirror payload size exceeds limit: "
                          << current_header_.payload_size;
        return BAD_VALUE;
      }
      read_pos_ += kMirrorHeaderSize;
      have_header_ = true;
    }

    const size_t payload_available = buffer_.size() - read_pos_;
    if (payload_available < current_header_.payload_size) {
      break;
    }

    const uint8_t* payload_ptr = buffer_.data() + read_pos_;
    const size_t payload_len = current_header_.payload_size;
    const MirrorPacketHeader hdr = current_header_;
    read_pos_ += payload_len;
    have_header_ = false;

    const status_t status = HandlePacket(hdr, payload_ptr, payload_len);
    if (status != OK) {
      return status;
    }
  }

  if (read_pos_ > 0) {
    if (read_pos_ == buffer_.size()) {
      buffer_.clear();
      read_pos_ = 0;
    } else if (read_pos_ >= 64 * 1024) {
      buffer_.erase(buffer_.begin(),
                    buffer_.begin() + static_cast<std::ptrdiff_t>(read_pos_));
      read_pos_ = 0;
    }
  }

  return OK;
}

status_t MirrorPacketParser::HandlePacket(const MirrorPacketHeader& header,
                                          const uint8_t* payload,
                                          size_t payload_size) {
  switch (header.payload_type) {
    case MirrorPayloadType::kVideoData:
      return HandleVideoData(header, payload, payload_size);
    case MirrorPayloadType::kCodecConfig:
      return HandleCodecConfig(header, payload, payload_size);
    case MirrorPayloadType::kHeartbeat:
      if (callbacks_.on_heartbeat) {
        callbacks_.on_heartbeat();
      }
      return OK;
    case MirrorPayloadType::kStreamingReport:
      // Informational per-second report from sender; safe to ignore.
      return OK;
    case MirrorPayloadType::kUnknown:
      AVE_LOG(LS_VERBOSE) << "AirPlay mirror ignoring unknown packet type "
                          << static_cast<int>(header.raw_type)
                          << " size=" << payload_size;
      return OK;
  }
  return OK;
}

status_t MirrorPacketParser::HandleCodecConfig(const MirrorPacketHeader& header,
                                               const uint8_t* payload,
                                               size_t payload_size) {
  if (header.option_flags == 0x56 || header.option_flags == 0x5e) {
    if (!video_paused_) {
      video_paused_ = true;
      if (callbacks_.on_video_paused) {
        callbacks_.on_video_paused();
      }
    }
  } else if (header.option_flags == 0x16 || header.option_flags == 0x1e) {
    if (video_paused_) {
      video_paused_ = false;
      if (callbacks_.on_video_resumed) {
        callbacks_.on_video_resumed();
      }
    }
  }

  if (payload_size == 0) {
    AVE_LOG(LS_WARNING)
        << "AirPlay mirror received empty codec config packet (possibly HEVC "
           "without multi-codec feature bit enabled)";
    return OK;
  }

  const bool is_hevc =
      payload_size >= 8 && std::memcmp(payload + 4, kHvc1Tag.data(), 4) == 0;
  const media::CodecId detected_codec = is_hevc
                                            ? media::CodecId::AVE_CODEC_ID_HEVC
                                            : media::CodecId::AVE_CODEC_ID_H264;
  if (codec_id_ != media::CodecId::AVE_CODEC_ID_NONE &&
      codec_id_ != detected_codec) {
    AVE_LOG(LS_ERROR) << "AirPlay mirror unexpected mid-stream codec change";
    return BAD_VALUE;
  }
  codec_id_ = detected_codec;

  std::vector<uint8_t> annexb_csd;
  const bool ok = is_hevc ? ParseHevcHvc1(payload, payload_size, &annexb_csd)
                          : ParseH264Avcc(payload, payload_size, &annexb_csd);
  if (!ok) {
    AVE_LOG(LS_ERROR) << "AirPlay mirror failed to parse "
                      << (is_hevc ? "H.265 hvc1" : "H.264 avcC")
                      << " codec config (size=" << payload_size << ")";
    return OK;
  }

  pending_csd_ = annexb_csd;
  pending_csd_ntp_ = header.ntp_timestamp_raw;

  AVE_LOG(LS_INFO) << "AirPlay mirror codec config: "
                   << (is_hevc ? "HEVC" : "H.264") << " " << header.width << "x"
                   << header.height << " (source " << header.width_source << "x"
                   << header.height_source
                   << ") csd_bytes=" << annexb_csd.size();

  if (callbacks_.on_codec_config) {
    MirrorCodecConfig config;
    config.codec_id = codec_id_;
    config.width = header.width;
    config.height = header.height;
    config.width_source = header.width_source;
    config.height_source = header.height_source;
    config.annexb_csd = std::move(annexb_csd);
    callbacks_.on_codec_config(config);
  }

  return OK;
}

status_t MirrorPacketParser::HandleVideoData(const MirrorPacketHeader& header,
                                             const uint8_t* payload,
                                             size_t payload_size) {
  if (payload_size == 0) {
    return OK;
  }

  // Discard stale pending CSD if its NTP timestamp does not match this frame.
  if (!pending_csd_.empty() && header.ntp_timestamp_raw != pending_csd_ntp_) {
    pending_csd_.clear();
  }

  const size_t csd_len = pending_csd_.size();
  MirrorVideoFrame frame;
  frame.codec_id = (codec_id_ != media::CodecId::AVE_CODEC_ID_NONE)
                       ? codec_id_
                       : media::CodecId::AVE_CODEC_ID_H264;
  frame.ntp_timestamp_raw = header.ntp_timestamp_raw;
  frame.is_keyframe = (header.subtype == 0x10);
  frame.data.resize(csd_len + payload_size);

  if (csd_len > 0) {
    std::memcpy(frame.data.data(), pending_csd_.data(), csd_len);
  }

  uint8_t* decrypted = frame.data.data() + csd_len;
  const status_t status = cipher_.Process(payload, decrypted, payload_size);
  if (status != OK) {
    AVE_LOG(LS_ERROR) << "AirPlay mirror AES-CTR decrypt failed: " << status;
    return status;
  }

  // Convert 4-byte big-endian AVCC/HVCC length prefixes to Annex-B start codes
  // in place and validate NAL unit framing and forbidden_zero_bit.
  size_t offset = 0;
  size_t nal_count = 0;
  bool valid = true;
  const bool is_hevc = (frame.codec_id == media::CodecId::AVE_CODEC_ID_HEVC);

  while (offset < payload_size) {
    if (offset + 4 > payload_size) {
      valid = false;
      break;
    }
    const uint32_t nal_len = ReadBe32(decrypted + offset);
    if (nal_len == 0 || nal_len > payload_size - offset - 4) {
      valid = false;
      break;
    }
    std::memcpy(decrypted + offset, kAnnexBStartCode.data(), 4);
    offset += 4;
    ++nal_count;

    // forbidden_zero_bit must be 0 in both H.264 and H.265.
    if ((decrypted[offset] & 0x80U) != 0) {
      valid = false;
      break;
    }

    if (is_hevc) {
      const uint8_t nal_type = (decrypted[offset] >> 1U) & 0x3FU;
      // IDR_W_RADL (19), IDR_N_LP (20), CRA_NUT (21)
      if (nal_type == 19 || nal_type == 20 || nal_type == 21) {
        frame.is_keyframe = true;
      }
    } else {
      const uint8_t nal_type = decrypted[offset] & 0x1FU;
      if (nal_type == 5) {
        frame.is_keyframe = true;
      }
    }

    offset += nal_len;
  }

  if (offset != payload_size || nal_count == 0) {
    valid = false;
  }

  frame.valid = valid;
  frame.nal_count = nal_count;
  if (csd_len > 0) {
    frame.nal_count += is_hevc ? 3U : 2U;
    pending_csd_.clear();
  }

  if (!valid) {
    AVE_LOG(LS_WARNING) << "AirPlay mirror decrypted NAL framing invalid (size="
                        << payload_size << "); dropping frame";
    return OK;
  }

  if (callbacks_.on_video_frame) {
    callbacks_.on_video_frame(std::move(frame));
  }
  return OK;
}

}  // namespace airplay
}  // namespace cast
}  // namespace ave
