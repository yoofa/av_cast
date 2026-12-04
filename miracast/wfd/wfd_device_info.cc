/*
 * wfd_device_info.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/miracast/wfd/wfd_device_info.h"

#include <sstream>

namespace ave {
namespace cast {
namespace miracast {

namespace {

constexpr uint8_t kSubelemIdDeviceInfo = 0;
constexpr uint8_t kSubelemIdR2DeviceInfo = 9;
constexpr uint16_t kDeviceInfoPayloadLen = 6;
constexpr uint16_t kR2DeviceInfoPayloadLen = 2;

// WFD Device Information Bitmap bits (Wi-Fi Display Spec Table 5-3).
constexpr uint16_t kBitDeviceTypeMask = 0x0003;
constexpr uint16_t kBitCoupledSinkAtSource = 1u << 2;
constexpr uint16_t kBitCoupledSinkAtSink = 1u << 3;
constexpr uint16_t kBitSessionAvailMask = 0x0030;
constexpr uint16_t kBitSessionAvailYes = 0x0010;
constexpr uint16_t kBitWsdSupported = 1u << 6;
constexpr uint16_t kBitPreferredConnectivityTdls = 1u << 7;
constexpr uint16_t kBitContentProtection = 1u << 8;
constexpr uint16_t kBitTimeSync = 1u << 9;
constexpr uint16_t kBitAudioUnsupportedAtPrimarySink = 1u << 10;
constexpr uint16_t kBitAudioOnlyAtSource = 1u << 11;
constexpr uint16_t kBitTdlsPersistentGroup = 1u << 12;
constexpr uint16_t kBitTdlsPersistentGroupReinvoke = 1u << 13;

void AppendBe16(std::vector<uint8_t>* out, uint16_t value) {
  out->push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
  out->push_back(static_cast<uint8_t>(value & 0xFF));
}

uint16_t ReadBe16(const uint8_t* ptr) {
  return static_cast<uint16_t>((static_cast<uint16_t>(ptr[0]) << 8) | ptr[1]);
}

}  // namespace

// static
WfdDeviceInfo WfdDeviceInfo::CreatePrimarySink(uint16_t control_port,
                                               uint16_t max_throughput_mbps,
                                               bool session_available,
                                               bool content_protection) {
  WfdDeviceInfo info;
  info.device_type = WfdDeviceType::kPrimarySink;
  info.session_available = session_available;
  info.content_protection_supported = content_protection;
  info.control_port = control_port;
  info.max_throughput_mbps = max_throughput_mbps;
  return info;
}

uint16_t WfdDeviceInfo::ToDeviceInfoBitmap() const {
  uint16_t bitmap = static_cast<uint16_t>(device_type) & kBitDeviceTypeMask;
  if (coupled_sink_supported_by_source) {
    bitmap |= kBitCoupledSinkAtSource;
  }
  if (coupled_sink_supported_by_sink) {
    bitmap |= kBitCoupledSinkAtSink;
  }
  if (session_available) {
    bitmap |= kBitSessionAvailYes;
  }
  if (wsd_supported) {
    bitmap |= kBitWsdSupported;
  }
  if (prefer_tdls) {
    bitmap |= kBitPreferredConnectivityTdls;
  }
  if (content_protection_supported) {
    bitmap |= kBitContentProtection;
  }
  if (time_sync_supported) {
    bitmap |= kBitTimeSync;
  }
  if (audio_unsupported_at_primary_sink) {
    bitmap |= kBitAudioUnsupportedAtPrimarySink;
  }
  if (audio_only_supported_at_source) {
    bitmap |= kBitAudioOnlyAtSource;
  }
  if (tdls_persistent_group) {
    bitmap |= kBitTdlsPersistentGroup;
  }
  if (tdls_persistent_group_reinvoke) {
    bitmap |= kBitTdlsPersistentGroupReinvoke;
  }
  return bitmap;
}

// static
WfdDeviceInfo WfdDeviceInfo::FromDeviceInfoBitmap(
    uint16_t bitmap,
    uint16_t control_port,
    uint16_t max_throughput_mbps) {
  WfdDeviceInfo info;
  info.device_type = static_cast<WfdDeviceType>(bitmap & kBitDeviceTypeMask);
  info.coupled_sink_supported_by_source =
      (bitmap & kBitCoupledSinkAtSource) != 0;
  info.coupled_sink_supported_by_sink = (bitmap & kBitCoupledSinkAtSink) != 0;
  info.session_available =
      (bitmap & kBitSessionAvailMask) == kBitSessionAvailYes;
  info.wsd_supported = (bitmap & kBitWsdSupported) != 0;
  info.prefer_tdls = (bitmap & kBitPreferredConnectivityTdls) != 0;
  info.content_protection_supported = (bitmap & kBitContentProtection) != 0;
  info.time_sync_supported = (bitmap & kBitTimeSync) != 0;
  info.audio_unsupported_at_primary_sink =
      (bitmap & kBitAudioUnsupportedAtPrimarySink) != 0;
  info.audio_only_supported_at_source = (bitmap & kBitAudioOnlyAtSource) != 0;
  info.tdls_persistent_group = (bitmap & kBitTdlsPersistentGroup) != 0;
  info.tdls_persistent_group_reinvoke =
      (bitmap & kBitTdlsPersistentGroupReinvoke) != 0;
  info.control_port = control_port;
  info.max_throughput_mbps = max_throughput_mbps;
  return info;
}

std::vector<uint8_t> WfdDeviceInfo::SerializeSubelements() const {
  std::vector<uint8_t> out;
  out.reserve(has_r2 ? 14 : 9);

  // Subelement ID 0: WFD Device Information (6 bytes payload).
  out.push_back(kSubelemIdDeviceInfo);
  AppendBe16(&out, kDeviceInfoPayloadLen);
  AppendBe16(&out, ToDeviceInfoBitmap());
  AppendBe16(&out, control_port);
  AppendBe16(&out, max_throughput_mbps);

  if (has_r2) {
    out.push_back(kSubelemIdR2DeviceInfo);
    AppendBe16(&out, kR2DeviceInfoPayloadLen);
    AppendBe16(&out, r2_device_info_bitmap);
  }
  return out;
}

// static
status_t WfdDeviceInfo::ParseSubelements(const std::vector<uint8_t>& raw,
                                         WfdDeviceInfo* out) {
  if (!out) {
    return BAD_VALUE;
  }
  if (raw.empty()) {
    return NAME_NOT_FOUND;
  }

  bool found_device_info = false;
  WfdDeviceInfo parsed;
  bool found_r2 = false;
  uint16_t r2_bitmap = 0;

  size_t pos = 0;
  while (pos < raw.size()) {
    if (pos + 3 > raw.size()) {
      return BAD_VALUE;
    }
    const uint8_t id = raw[pos];
    const uint16_t len = ReadBe16(&raw[pos + 1]);
    pos += 3;
    if (pos + len > raw.size()) {
      return BAD_VALUE;
    }

    if (id == kSubelemIdDeviceInfo) {
      if (len != kDeviceInfoPayloadLen) {
        return BAD_VALUE;
      }
      const uint16_t bitmap = ReadBe16(&raw[pos]);
      const uint16_t port = ReadBe16(&raw[pos + 2]);
      const uint16_t max_tp = ReadBe16(&raw[pos + 4]);
      parsed = FromDeviceInfoBitmap(bitmap, port, max_tp);
      found_device_info = true;
    } else if (id == kSubelemIdR2DeviceInfo) {
      if (len != kR2DeviceInfoPayloadLen) {
        return BAD_VALUE;
      }
      r2_bitmap = ReadBe16(&raw[pos]);
      found_r2 = true;
    }

    pos += len;
  }

  if (!found_device_info) {
    return NAME_NOT_FOUND;
  }

  parsed.has_r2 = found_r2;
  parsed.r2_device_info_bitmap = r2_bitmap;
  *out = parsed;
  return OK;
}

std::string WfdDeviceInfo::ToString() const {
  std::ostringstream oss;
  oss << "WfdDeviceInfo{type=" << WfdDeviceTypeToString(device_type)
      << ", avail=" << (session_available ? "yes" : "no")
      << ", port=" << control_port << ", max_tp=" << max_throughput_mbps
      << "Mbps, cp=" << (content_protection_supported ? "yes" : "no");
  if (has_r2) {
    oss << ", r2=0x" << std::hex << r2_device_info_bitmap << std::dec;
  }
  oss << "}";
  return oss.str();
}

}  // namespace miracast
}  // namespace cast
}  // namespace ave
