/*
 * wfd_capabilities.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_MIRACAST_WFD_WFD_CAPABILITIES_H_
#define AV_CAST_MIRACAST_WFD_WFD_CAPABILITIES_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "av_cast/miracast/wfd/wfd_types.h"

namespace ave {
namespace cast {
namespace miracast {

struct WfdAudioCodecCapability {
  WfdAudioCodec codec = WfdAudioCodec::kLpcm;
  uint32_t modes = 0;
  uint8_t latency = 0;  // Units of 5 ms.
};

struct WfdH264CodecCapability {
  uint8_t profile = wfd_h264_profile::kConstrainedBaseline;
  uint8_t level = wfd_h264_level::kLevel4_1;
  uint32_t cea_support = 0;
  uint32_t vesa_support = 0;
  uint32_t hh_support = 0;
  uint8_t latency = 0;
  uint16_t min_slice_size = 0;
  uint16_t slice_enc_params = 0;
  uint8_t frame_rate_control = 0;
  uint16_t max_hres = 0;  // 0 formats as "none".
  uint16_t max_vres = 0;  // 0 formats as "none".
};

// Local Sink capabilities reported during WFD M3 GET_PARAMETER negotiation.
struct WfdCapabilities {
  // Native resolution/table indicator byte (bits 7:3 = index, bits 2:0 =
  // selection: 0=CEA, 1=VESA, 2=HH). 0x38 = CEA index 7 (1920x1080p30).
  uint8_t native_video_format = 0x38;
  uint8_t preferred_display_mode_supported = 0x00;
  std::vector<WfdH264CodecCapability> h264_codecs;

  std::vector<WfdAudioCodecCapability> audio_codecs;

  uint16_t rtp_port0 = kDefaultMiracastRtpPort;
  uint16_t rtp_port1 = 0;

  std::string content_protection = "none";
  std::string video_3d_formats = "none";
  std::string display_edid = "none";
  std::string coupled_sink = "00 none";
  std::string uibc_capability = "none";
  std::string i2c = "none";
  bool standby_resume_supported = true;
  // 0x05 = HDMI, 0x07 = Internal/Undefined. Empty formats as "none".
  std::string connector_type = "05";

  // Returns sensible default capabilities for a 1080p30 / 720p60 Miracast
  // Primary Sink with LPCM and AAC audio.
  static WfdCapabilities CreateDefaultSink(
      uint16_t rtp_port0 = kDefaultMiracastRtpPort,
      uint16_t rtp_port1 = 0);

  std::string FormatVideoFormats() const;
  std::string FormatAudioCodecs() const;
  std::string FormatClientRtpPorts() const;

  // Formats the response value for a single WFD M3 parameter name.
  // Returns std::nullopt if the parameter name is unknown.
  std::optional<std::string> FormatParameterValue(const std::string& key) const;
};

// Decodes the first set resolution bit from CEA / VESA / HH masks into a
// concrete WfdVideoMode (used when parsing M4 negotiated wfd_video_formats).
WfdVideoMode DecodeWfdVideoMode(uint32_t cea_mask,
                                uint32_t vesa_mask,
                                uint32_t hh_mask);

}  // namespace miracast
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_MIRACAST_WFD_WFD_CAPABILITIES_H_
