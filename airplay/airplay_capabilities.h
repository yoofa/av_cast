/*
 * airplay_capabilities.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_AIRPLAY_AIRPLAY_CAPABILITIES_H_
#define AV_CAST_AIRPLAY_AIRPLAY_CAPABILITIES_H_

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "av_cast/airplay/airplay_config.h"
#include "av_cast/airplay/auth/airplay_crypto.h"
#include "av_cast/airplay/plist.h"

namespace ave {
namespace cast {
namespace airplay {

// Builds AirPlay & RAOP DNS-SD TXT records, feature bitmasks, and GET /info
// binary plist responses (UxPlay-compatible AirPlay Screen Mirroring profile).
class AirPlayCapabilities {
 public:
  AirPlayCapabilities(const AirPlayConfig& config,
                      const std::array<uint8_t, 6>& hw_address,
                      const Ed25519Key& public_key);

  uint32_t features_low() const { return features_low_; }
  uint32_t features_high() const { return features_high_; }
  uint64_t features_u64() const {
    return (static_cast<uint64_t>(features_high_) << 32) | features_low_;
  }
  std::string FeaturesHexString() const;
  std::string PublicKeyHex() const { return pk_hex_; }
  std::string DeviceIdColon() const { return device_id_colon_; }
  std::string DeviceIdPlain() const { return device_id_plain_; }

  // Service instance names for MdnsManager:
  //   _airplay._tcp -> "<device_name>"
  //   _raop._tcp    -> "<AABBCCDDEEFF>@<device_name>"
  std::string AirPlayServiceName() const;
  std::string RaopServiceName() const;

  // TXT records formatted for base::net::mdns::MdnsServiceInfo::txt_records.
  std::map<std::string, std::vector<uint8_t>> BuildAirPlayTxtMap() const;
  std::map<std::string, std::vector<uint8_t>> BuildRaopTxtMap() const;

  // DNS-SD wire-encoded TXT buffers (length-prefixed "k=v" entries) used for
  // txtAirPlay / txtRAOP inside GET /info responses.
  std::vector<uint8_t> BuildAirPlayTxtWire() const;
  std::vector<uint8_t> BuildRaopTxtWire() const;

  // Builds the GET /info binary plist response matching iOS/macOS expectations.
  PlistValue BuildInfoPlist(bool include_txt_airplay,
                            bool include_txt_raop,
                            bool txt_only,
                            double initial_volume_db = 0.0) const;

 private:
  static std::vector<uint8_t> EncodeTxtWire(
      const std::map<std::string, std::vector<uint8_t>>& txt);

  AirPlayConfig config_;
  Ed25519Key public_key_{};
  std::string pk_hex_;
  std::string device_id_colon_;
  std::string device_id_plain_;
  uint32_t features_low_ = 0x5A7FFEE6U;
  uint32_t features_high_ = 0x0U;
};

}  // namespace airplay
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_AIRPLAY_AIRPLAY_CAPABILITIES_H_
