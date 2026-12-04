/*
 * wfd_device_info.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_MIRACAST_WFD_WFD_DEVICE_INFO_H_
#define AV_CAST_MIRACAST_WFD_WFD_DEVICE_INFO_H_

#include <cstdint>
#include <string>
#include <vector>

#include "av_cast/miracast/wfd/wfd_types.h"
#include "base/errors.h"

namespace ave {
namespace cast {
namespace miracast {

// Represents Wi-Fi Display (WFD) Device Information Subelement (ID 0) and
// optional R2 Device Information Subelement (ID 9), serialized/parsed in the
// unified TLV format expected by base::WifiP2pManager::SetWfdSubelements():
//   repeated [subelem_id (1B)][be16_length (2B)][payload (length B)]
struct WfdDeviceInfo {
  WfdDeviceType device_type = WfdDeviceType::kPrimarySink;
  bool coupled_sink_supported_by_source = false;
  bool coupled_sink_supported_by_sink = false;
  bool session_available = true;
  bool wsd_supported = false;
  // false = P2P, true = TDLS.
  bool prefer_tdls = false;
  bool content_protection_supported = false;
  bool time_sync_supported = false;
  bool audio_unsupported_at_primary_sink = false;
  bool audio_only_supported_at_source = false;
  bool tdls_persistent_group = false;
  bool tdls_persistent_group_reinvoke = false;

  // Session management control port (RTSP TCP port, usually 7236).
  uint16_t control_port = kDefaultWfdRtspPort;
  // Maximum average throughput in Mbps.
  uint16_t max_throughput_mbps = kDefaultWfdMaxThroughputMbps;

  // Optional WFD R2 Device Information (Subelement ID 9).
  bool has_r2 = false;
  uint16_t r2_device_info_bitmap = 0;

  static WfdDeviceInfo CreatePrimarySink(
      uint16_t control_port = kDefaultWfdRtspPort,
      uint16_t max_throughput_mbps = kDefaultWfdMaxThroughputMbps,
      bool session_available = true,
      bool content_protection = false);

  bool IsSource() const {
    return device_type == WfdDeviceType::kSource ||
           device_type == WfdDeviceType::kDualRole;
  }

  bool IsSink() const {
    return device_type == WfdDeviceType::kPrimarySink ||
           device_type == WfdDeviceType::kSecondarySink ||
           device_type == WfdDeviceType::kDualRole;
  }

  uint16_t ToDeviceInfoBitmap() const;
  static WfdDeviceInfo FromDeviceInfoBitmap(uint16_t bitmap,
                                            uint16_t control_port,
                                            uint16_t max_throughput_mbps);

  // Serializes to the unified WFD subelements byte format for WifiP2pManager.
  std::vector<uint8_t> SerializeSubelements() const;

  // Parses WFD Device Info from unified WFD subelements bytes.
  // Returns:
  //   OK             - Device Info subelement (ID 0) found and decoded.
  //   NAME_NOT_FOUND - Buffer is empty or contains no Device Info subelement.
  //   BAD_VALUE      - Malformed TLV framing or invalid Device Info length.
  static status_t ParseSubelements(const std::vector<uint8_t>& raw,
                                   WfdDeviceInfo* out);

  std::string ToString() const;
};

}  // namespace miracast
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_MIRACAST_WFD_WFD_DEVICE_INFO_H_
