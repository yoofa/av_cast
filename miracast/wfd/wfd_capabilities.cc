/*
 * wfd_capabilities.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/miracast/wfd/wfd_capabilities.h"

#include <cstdio>
#include <sstream>

namespace ave {
namespace cast {
namespace miracast {

namespace {

std::string Hex2(uint8_t v) {
  char buf[4];
  std::snprintf(buf, sizeof(buf), "%02x", static_cast<unsigned>(v));
  return buf;
}

std::string Hex4(uint16_t v) {
  char buf[8];
  std::snprintf(buf, sizeof(buf), "%04x", static_cast<unsigned>(v));
  return buf;
}

std::string Hex8(uint32_t v) {
  char buf[12];
  std::snprintf(buf, sizeof(buf), "%08x", static_cast<unsigned>(v));
  return buf;
}

// CEA Table 5-14 (bits 0..16).
constexpr WfdVideoMode kCeaModes[] = {
    {640, 480, 60, false},    // bit 0
    {720, 480, 60, false},    // bit 1
    {720, 480, 60, true},     // bit 2
    {720, 576, 50, false},    // bit 3
    {720, 576, 50, true},     // bit 4
    {1280, 720, 30, false},   // bit 5
    {1280, 720, 60, false},   // bit 6
    {1920, 1080, 30, false},  // bit 7
    {1920, 1080, 60, false},  // bit 8
    {1920, 1080, 60, true},   // bit 9
    {1280, 720, 25, false},   // bit 10
    {1280, 720, 50, false},   // bit 11
    {1920, 1080, 25, false},  // bit 12
    {1920, 1080, 50, false},  // bit 13
    {1920, 1080, 50, true},   // bit 14
    {1280, 720, 24, false},   // bit 15
    {1920, 1080, 24, false},  // bit 16
};

// VESA Table 5-15 (common bits 0..28).
constexpr WfdVideoMode kVesaModes[] = {
    {800, 600, 30, false},    // bit 0
    {800, 600, 60, false},    // bit 1
    {1024, 768, 30, false},   // bit 2
    {1024, 768, 60, false},   // bit 3
    {1152, 864, 30, false},   // bit 4
    {1152, 864, 60, false},   // bit 5
    {1280, 768, 30, false},   // bit 6
    {1280, 768, 60, false},   // bit 7
    {1280, 800, 30, false},   // bit 8
    {1280, 800, 60, false},   // bit 9
    {1360, 768, 30, false},   // bit 10
    {1360, 768, 60, false},   // bit 11
    {1366, 768, 30, false},   // bit 12
    {1366, 768, 60, false},   // bit 13
    {1280, 1024, 30, false},  // bit 14
    {1280, 1024, 60, false},  // bit 15
    {1400, 1050, 30, false},  // bit 16
    {1400, 1050, 60, false},  // bit 17
    {1440, 900, 30, false},   // bit 18
    {1440, 900, 60, false},   // bit 19
    {1600, 900, 30, false},   // bit 20
    {1600, 900, 60, false},   // bit 21
    {1600, 1200, 30, false},  // bit 22
    {1600, 1200, 60, false},  // bit 23
    {1680, 1024, 30, false},  // bit 24
    {1680, 1024, 60, false},  // bit 25
    {1680, 1050, 30, false},  // bit 26
    {1680, 1050, 60, false},  // bit 27
    {1920, 1200, 30, false},  // bit 28
};

// Handheld (HH) Table 5-16 (bits 0..11).
constexpr WfdVideoMode kHhModes[] = {
    {800, 480, 30, false},  // bit 0
    {800, 480, 60, false},  // bit 1
    {854, 480, 30, false},  // bit 2
    {854, 480, 60, false},  // bit 3
    {864, 480, 30, false},  // bit 4
    {864, 480, 60, false},  // bit 5
    {640, 360, 30, false},  // bit 6
    {640, 360, 60, false},  // bit 7
    {960, 540, 30, false},  // bit 8
    {960, 540, 60, false},  // bit 9
    {848, 480, 30, false},  // bit 10
    {848, 480, 60, false},  // bit 11
};

}  // namespace

// static
WfdCapabilities WfdCapabilities::CreateDefaultSink(uint16_t rtp_port0,
                                                   uint16_t rtp_port1) {
  WfdCapabilities caps;
  caps.native_video_format = 0x38;  // CEA 1920x1080p30
  caps.preferred_display_mode_supported = 0x00;
  caps.rtp_port0 = rtp_port0;
  caps.rtp_port1 = rtp_port1;

  const uint32_t default_cea =
      wfd_cea_resolution::k640x480p60 | wfd_cea_resolution::k720x480p60 |
      wfd_cea_resolution::k720x576p50 | wfd_cea_resolution::k1280x720p30 |
      wfd_cea_resolution::k1280x720p60 | wfd_cea_resolution::k1920x1080p30 |
      wfd_cea_resolution::k1920x1080p60 | wfd_cea_resolution::k1280x720p25 |
      wfd_cea_resolution::k1280x720p50 | wfd_cea_resolution::k1920x1080p25 |
      wfd_cea_resolution::k1920x1080p50 | wfd_cea_resolution::k1280x720p24 |
      wfd_cea_resolution::k1920x1080p24;
  constexpr uint32_t kDefaultVesa = 0x1fffffff;
  constexpr uint32_t kDefaultHh = 0x00000fff;

  // Advertise both Constrained High Profile (CHP) and Constrained Baseline
  // Profile (CBP) up to Level 4.2 for broad interoperability with Android and
  // Windows Miracast Sources.
  WfdH264CodecCapability chp;
  chp.profile = wfd_h264_profile::kConstrainedHigh;
  chp.level = wfd_h264_level::kLevel4_2;
  chp.cea_support = default_cea;
  chp.vesa_support = kDefaultVesa;
  chp.hh_support = kDefaultHh;
  caps.h264_codecs.push_back(chp);

  WfdH264CodecCapability cbp;
  cbp.profile = wfd_h264_profile::kConstrainedBaseline;
  cbp.level = wfd_h264_level::kLevel4_2;
  cbp.cea_support = default_cea;
  cbp.vesa_support = kDefaultVesa;
  cbp.hh_support = kDefaultHh;
  caps.h264_codecs.push_back(cbp);

  // LPCM (44.1/48 kHz 2ch) + AAC (48 kHz 2ch).
  caps.audio_codecs.push_back(
      {WfdAudioCodec::kLpcm,
       wfd_audio_modes::kLpcm44_1kHz2Ch | wfd_audio_modes::kLpcm48kHz2Ch, 0});
  caps.audio_codecs.push_back(
      {WfdAudioCodec::kAac, wfd_audio_modes::kAac48kHz2Ch, 0});
  return caps;
}

std::string WfdCapabilities::FormatVideoFormats() const {
  if (h264_codecs.empty()) {
    return "none";
  }
  std::ostringstream oss;
  oss << Hex2(native_video_format) << " "
      << Hex2(preferred_display_mode_supported);
  for (size_t i = 0; i < h264_codecs.size(); ++i) {
    const auto& c = h264_codecs[i];
    oss << (i == 0 ? " " : ", ") << Hex2(c.profile) << " " << Hex2(c.level)
        << " " << Hex8(c.cea_support) << " " << Hex8(c.vesa_support) << " "
        << Hex8(c.hh_support) << " " << Hex2(c.latency) << " "
        << Hex4(c.min_slice_size) << " " << Hex4(c.slice_enc_params) << " "
        << Hex2(c.frame_rate_control) << " "
        << (c.max_hres > 0 ? Hex4(c.max_hres) : "none") << " "
        << (c.max_vres > 0 ? Hex4(c.max_vres) : "none");
  }
  return oss.str();
}

std::string WfdCapabilities::FormatAudioCodecs() const {
  if (audio_codecs.empty()) {
    return "none";
  }
  std::ostringstream oss;
  for (size_t i = 0; i < audio_codecs.size(); ++i) {
    const auto& a = audio_codecs[i];
    if (i > 0) {
      oss << ", ";
    }
    oss << WfdAudioCodecToString(a.codec) << " " << Hex8(a.modes) << " "
        << Hex2(a.latency);
  }
  return oss.str();
}

std::string WfdCapabilities::FormatClientRtpPorts() const {
  std::ostringstream oss;
  oss << "RTP/AVP/UDP;unicast " << rtp_port0 << " " << rtp_port1
      << " mode=play";
  return oss.str();
}

std::optional<std::string> WfdCapabilities::FormatParameterValue(
    const std::string& key) const {
  if (key == "wfd_video_formats") {
    return FormatVideoFormats();
  }
  if (key == "wfd_audio_codecs") {
    return FormatAudioCodecs();
  }
  if (key == "wfd_client_rtp_ports") {
    return FormatClientRtpPorts();
  }
  if (key == "wfd_content_protection") {
    return content_protection.empty() ? "none" : content_protection;
  }
  if (key == "wfd_3d_video_formats") {
    return video_3d_formats.empty() ? "none" : video_3d_formats;
  }
  if (key == "wfd_display_edid") {
    return display_edid.empty() ? "none" : display_edid;
  }
  if (key == "wfd_coupled_sink") {
    return coupled_sink.empty() ? "00 none" : coupled_sink;
  }
  if (key == "wfd_uibc_capability") {
    return uibc_capability.empty() ? "none" : uibc_capability;
  }
  if (key == "wfd_standby_resume_capability") {
    return standby_resume_supported ? "supported" : "none";
  }
  if (key == "wfd_connector_type") {
    return connector_type.empty() ? "none" : connector_type;
  }
  if (key == "wfd_I2C") {
    return i2c.empty() ? "none" : i2c;
  }
  return std::nullopt;
}

WfdVideoMode DecodeWfdVideoMode(uint32_t cea_mask,
                                uint32_t vesa_mask,
                                uint32_t hh_mask) {
  if (cea_mask != 0) {
    for (size_t i = 0; i < sizeof(kCeaModes) / sizeof(kCeaModes[0]); ++i) {
      if ((cea_mask & (1u << i)) != 0) {
        return kCeaModes[i];
      }
    }
  }
  if (vesa_mask != 0) {
    for (size_t i = 0; i < sizeof(kVesaModes) / sizeof(kVesaModes[0]); ++i) {
      if ((vesa_mask & (1u << i)) != 0) {
        return kVesaModes[i];
      }
    }
  }
  if (hh_mask != 0) {
    for (size_t i = 0; i < sizeof(kHhModes) / sizeof(kHhModes[0]); ++i) {
      if ((hh_mask & (1u << i)) != 0) {
        return kHhModes[i];
      }
    }
  }
  return {};
}

}  // namespace miracast
}  // namespace cast
}  // namespace ave
