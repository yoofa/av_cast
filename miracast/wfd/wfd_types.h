/*
 * wfd_types.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_MIRACAST_WFD_WFD_TYPES_H_
#define AV_CAST_MIRACAST_WFD_WFD_TYPES_H_

#include <cstdint>
#include <string>

namespace ave {
namespace cast {
namespace miracast {

// Wi-Fi Display Specification v1.1 default constants.
inline constexpr uint16_t kDefaultWfdRtspPort = 7236;
inline constexpr uint16_t kDefaultWfdMaxThroughputMbps = 50;
inline constexpr uint16_t kDefaultMiracastRtpPort = 19000;
inline constexpr const char* kWfdOptionTag = "org.wfa.wfd1.0";

// WFD Device Information Subelement (ID = 0) Device Type (bits 1:0).
enum class WfdDeviceType : uint8_t {
  kSource = 0,
  kPrimarySink = 1,
  kSecondarySink = 2,
  kDualRole = 3,
};

// WFD M5 wfd_trigger_method values.
enum class WfdTriggerMethod {
  kSetup = 0,
  kPause,
  kTeardown,
  kPlay,
};

// WFD audio codecs defined in Table 5-12 of Wi-Fi Display Spec.
enum class WfdAudioCodec {
  kUnknown = 0,
  kLpcm,
  kAac,
  kAc3,
};

// WFD H.264 profile bitmap (Table 5-13).
namespace wfd_h264_profile {
inline constexpr uint8_t kConstrainedBaseline = 0x01;
inline constexpr uint8_t kConstrainedHigh = 0x02;
}  // namespace wfd_h264_profile

// WFD H.264 level bitmap (Table 5-13).
namespace wfd_h264_level {
inline constexpr uint8_t kLevel3_1 = 0x01;
inline constexpr uint8_t kLevel3_2 = 0x02;
inline constexpr uint8_t kLevel4_0 = 0x04;
inline constexpr uint8_t kLevel4_1 = 0x08;
inline constexpr uint8_t kLevel4_2 = 0x10;
}  // namespace wfd_h264_level

// Common CEA resolution bit positions (Table 5-14).
namespace wfd_cea_resolution {
inline constexpr uint32_t k640x480p60 = 1u << 0;
inline constexpr uint32_t k720x480p60 = 1u << 1;
inline constexpr uint32_t k720x480i60 = 1u << 2;
inline constexpr uint32_t k720x576p50 = 1u << 3;
inline constexpr uint32_t k720x576i50 = 1u << 4;
inline constexpr uint32_t k1280x720p30 = 1u << 5;
inline constexpr uint32_t k1280x720p60 = 1u << 6;
inline constexpr uint32_t k1920x1080p30 = 1u << 7;
inline constexpr uint32_t k1920x1080p60 = 1u << 8;
inline constexpr uint32_t k1920x1080i60 = 1u << 9;
inline constexpr uint32_t k1280x720p25 = 1u << 10;
inline constexpr uint32_t k1280x720p50 = 1u << 11;
inline constexpr uint32_t k1920x1080p25 = 1u << 12;
inline constexpr uint32_t k1920x1080p50 = 1u << 13;
inline constexpr uint32_t k1920x1080i50 = 1u << 14;
inline constexpr uint32_t k1280x720p24 = 1u << 15;
inline constexpr uint32_t k1920x1080p24 = 1u << 16;
}  // namespace wfd_cea_resolution

// Common WFD audio codec mode bitmasks (Table 5-12).
namespace wfd_audio_modes {
inline constexpr uint32_t kLpcm44_1kHz2Ch = 1u << 0;
inline constexpr uint32_t kLpcm48kHz2Ch = 1u << 1;

inline constexpr uint32_t kAac48kHz2Ch = 1u << 0;
inline constexpr uint32_t kAac48kHz4Ch = 1u << 1;
inline constexpr uint32_t kAac48kHz6Ch = 1u << 2;
inline constexpr uint32_t kAac48kHz8Ch = 1u << 3;

inline constexpr uint32_t kAc3_48kHz2Ch = 1u << 0;
inline constexpr uint32_t kAc3_48kHz4Ch = 1u << 1;
inline constexpr uint32_t kAc3_48kHz6Ch = 1u << 2;
}  // namespace wfd_audio_modes

struct WfdVideoMode {
  int width = 0;
  int height = 0;
  int fps = 0;
  bool interlaced = false;

  bool IsValid() const { return width > 0 && height > 0 && fps > 0; }
};

inline const char* WfdDeviceTypeToString(WfdDeviceType type) {
  switch (type) {
    case WfdDeviceType::kSource:
      return "WFD_SOURCE";
    case WfdDeviceType::kPrimarySink:
      return "PRIMARY_SINK";
    case WfdDeviceType::kSecondarySink:
      return "SECONDARY_SINK";
    case WfdDeviceType::kDualRole:
      return "DUAL_ROLE";
  }
  return "UNKNOWN";
}

inline const char* WfdTriggerMethodToString(WfdTriggerMethod method) {
  switch (method) {
    case WfdTriggerMethod::kSetup:
      return "SETUP";
    case WfdTriggerMethod::kPause:
      return "PAUSE";
    case WfdTriggerMethod::kTeardown:
      return "TEARDOWN";
    case WfdTriggerMethod::kPlay:
      return "PLAY";
  }
  return "UNKNOWN";
}

inline const char* WfdAudioCodecToString(WfdAudioCodec codec) {
  switch (codec) {
    case WfdAudioCodec::kLpcm:
      return "LPCM";
    case WfdAudioCodec::kAac:
      return "AAC";
    case WfdAudioCodec::kAc3:
      return "AC3";
    case WfdAudioCodec::kUnknown:
      return "UNKNOWN";
  }
  return "UNKNOWN";
}

}  // namespace miracast
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_MIRACAST_WFD_WFD_TYPES_H_
