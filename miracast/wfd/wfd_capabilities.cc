/*
 * wfd_capabilities.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/miracast/wfd/wfd_capabilities.h"

#include <array>
#include <cstdio>
#include <sstream>

namespace ave {
namespace cast {
namespace miracast {

namespace {

std::string Hex2(uint8_t v) {
  std::array<char, 4> buf{};
  std::snprintf(buf.data(), buf.size(), "%02x", static_cast<unsigned>(v));
  return buf.data();
}

std::string Hex4(uint16_t v) {
  std::array<char, 8> buf{};
  std::snprintf(buf.data(), buf.size(), "%04x", static_cast<unsigned>(v));
  return buf.data();
}

std::string Hex8(uint32_t v) {
  std::array<char, 12> buf{};
  std::snprintf(buf.data(), buf.size(), "%08x", static_cast<unsigned>(v));
  return buf.data();
}

// CEA Table 5-14 (bits 0..16).
constexpr std::array<WfdVideoMode, 17> kCeaModes = {{
    {.width = 640, .height = 480, .fps = 60, .interlaced = false},    // bit 0
    {.width = 720, .height = 480, .fps = 60, .interlaced = false},    // bit 1
    {.width = 720, .height = 480, .fps = 60, .interlaced = true},     // bit 2
    {.width = 720, .height = 576, .fps = 50, .interlaced = false},    // bit 3
    {.width = 720, .height = 576, .fps = 50, .interlaced = true},     // bit 4
    {.width = 1280, .height = 720, .fps = 30, .interlaced = false},   // bit 5
    {.width = 1280, .height = 720, .fps = 60, .interlaced = false},   // bit 6
    {.width = 1920, .height = 1080, .fps = 30, .interlaced = false},  // bit 7
    {.width = 1920, .height = 1080, .fps = 60, .interlaced = false},  // bit 8
    {.width = 1920, .height = 1080, .fps = 60, .interlaced = true},   // bit 9
    {.width = 1280, .height = 720, .fps = 25, .interlaced = false},   // bit 10
    {.width = 1280, .height = 720, .fps = 50, .interlaced = false},   // bit 11
    {.width = 1920, .height = 1080, .fps = 25, .interlaced = false},  // bit 12
    {.width = 1920, .height = 1080, .fps = 50, .interlaced = false},  // bit 13
    {.width = 1920, .height = 1080, .fps = 50, .interlaced = true},   // bit 14
    {.width = 1280, .height = 720, .fps = 24, .interlaced = false},   // bit 15
    {.width = 1920, .height = 1080, .fps = 24, .interlaced = false},  // bit 16
}};

// VESA Table 5-15 (common bits 0..28).
constexpr std::array<WfdVideoMode, 29> kVesaModes = {{
    {.width = 800, .height = 600, .fps = 30, .interlaced = false},    // bit 0
    {.width = 800, .height = 600, .fps = 60, .interlaced = false},    // bit 1
    {.width = 1024, .height = 768, .fps = 30, .interlaced = false},   // bit 2
    {.width = 1024, .height = 768, .fps = 60, .interlaced = false},   // bit 3
    {.width = 1152, .height = 864, .fps = 30, .interlaced = false},   // bit 4
    {.width = 1152, .height = 864, .fps = 60, .interlaced = false},   // bit 5
    {.width = 1280, .height = 768, .fps = 30, .interlaced = false},   // bit 6
    {.width = 1280, .height = 768, .fps = 60, .interlaced = false},   // bit 7
    {.width = 1280, .height = 800, .fps = 30, .interlaced = false},   // bit 8
    {.width = 1280, .height = 800, .fps = 60, .interlaced = false},   // bit 9
    {.width = 1360, .height = 768, .fps = 30, .interlaced = false},   // bit 10
    {.width = 1360, .height = 768, .fps = 60, .interlaced = false},   // bit 11
    {.width = 1366, .height = 768, .fps = 30, .interlaced = false},   // bit 12
    {.width = 1366, .height = 768, .fps = 60, .interlaced = false},   // bit 13
    {.width = 1280, .height = 1024, .fps = 30, .interlaced = false},  // bit 14
    {.width = 1280, .height = 1024, .fps = 60, .interlaced = false},  // bit 15
    {.width = 1400, .height = 1050, .fps = 30, .interlaced = false},  // bit 16
    {.width = 1400, .height = 1050, .fps = 60, .interlaced = false},  // bit 17
    {.width = 1440, .height = 900, .fps = 30, .interlaced = false},   // bit 18
    {.width = 1440, .height = 900, .fps = 60, .interlaced = false},   // bit 19
    {.width = 1600, .height = 900, .fps = 30, .interlaced = false},   // bit 20
    {.width = 1600, .height = 900, .fps = 60, .interlaced = false},   // bit 21
    {.width = 1600, .height = 1200, .fps = 30, .interlaced = false},  // bit 22
    {.width = 1600, .height = 1200, .fps = 60, .interlaced = false},  // bit 23
    {.width = 1680, .height = 1024, .fps = 30, .interlaced = false},  // bit 24
    {.width = 1680, .height = 1024, .fps = 60, .interlaced = false},  // bit 25
    {.width = 1680, .height = 1050, .fps = 30, .interlaced = false},  // bit 26
    {.width = 1680, .height = 1050, .fps = 60, .interlaced = false},  // bit 27
    {.width = 1920, .height = 1200, .fps = 30, .interlaced = false},  // bit 28
}};

// Handheld (HH) Table 5-16 (bits 0..11).
constexpr std::array<WfdVideoMode, 12> kHhModes = {{
    {.width = 800, .height = 480, .fps = 30, .interlaced = false},  // bit 0
    {.width = 800, .height = 480, .fps = 60, .interlaced = false},  // bit 1
    {.width = 854, .height = 480, .fps = 30, .interlaced = false},  // bit 2
    {.width = 854, .height = 480, .fps = 60, .interlaced = false},  // bit 3
    {.width = 864, .height = 480, .fps = 30, .interlaced = false},  // bit 4
    {.width = 864, .height = 480, .fps = 60, .interlaced = false},  // bit 5
    {.width = 640, .height = 360, .fps = 30, .interlaced = false},  // bit 6
    {.width = 640, .height = 360, .fps = 60, .interlaced = false},  // bit 7
    {.width = 960, .height = 540, .fps = 30, .interlaced = false},  // bit 8
    {.width = 960, .height = 540, .fps = 60, .interlaced = false},  // bit 9
    {.width = 848, .height = 480, .fps = 30, .interlaced = false},  // bit 10
    {.width = 848, .height = 480, .fps = 60, .interlaced = false},  // bit 11
}};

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
  caps.audio_codecs.push_back({.codec = WfdAudioCodec::kLpcm,
                               .modes = wfd_audio_modes::kLpcm44_1kHz2Ch |
                                        wfd_audio_modes::kLpcm48kHz2Ch,
                               .latency = 0});
  caps.audio_codecs.push_back({.codec = WfdAudioCodec::kAac,
                               .modes = wfd_audio_modes::kAac48kHz2Ch,
                               .latency = 0});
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
    for (size_t i = 0; i < kCeaModes.size(); ++i) {
      if ((cea_mask & (1u << i)) != 0) {
        return kCeaModes[i];
      }
    }
  }
  if (vesa_mask != 0) {
    for (size_t i = 0; i < kVesaModes.size(); ++i) {
      if ((vesa_mask & (1u << i)) != 0) {
        return kVesaModes[i];
      }
    }
  }
  if (hh_mask != 0) {
    for (size_t i = 0; i < kHhModes.size(); ++i) {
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
