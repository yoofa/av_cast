/*
 * airplay_capabilities.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/airplay/airplay_capabilities.h"

#include <cstdio>

namespace ave {
namespace cast {
namespace airplay {

namespace {

constexpr const char* kAirPlayPiUuid = "2e388006-13ba-4041-9a67-25dd4a43d536";
constexpr const char* kDisplayUuid = "e0ff8a27-6738-3d56-8a16-cc53aacee925";
constexpr uint32_t kDefaultFeaturesLow = 0x5A7FFEE6U;
constexpr uint32_t kFeatureHighSupportsScreenMultiCodec = 1U << (42 - 32);

std::vector<uint8_t> ToBytes(const std::string& s) {
  return {s.begin(), s.end()};
}

}  // namespace

AirPlayCapabilities::AirPlayCapabilities(
    const AirPlayConfig& config,
    const std::array<uint8_t, 6>& hw_address,
    const Ed25519Key& public_key)
    : config_(config),
      public_key_(public_key),
      pk_hex_(BytesToHexLower(public_key.data(), public_key.size())),
      device_id_colon_(FormatMacColonUpper(hw_address)),
      device_id_plain_(FormatMacPlainUpper(hw_address)),
      features_low_(kDefaultFeaturesLow),
      features_high_(config.support_hevc ? kFeatureHighSupportsScreenMultiCodec
                                         : 0U) {}

std::string AirPlayCapabilities::FeaturesHexString() const {
  std::array<char, 32> buf{};
  std::snprintf(buf.data(), buf.size(), "0x%X,0x%X", features_low_,
                features_high_);
  return {buf.data()};
}

std::string AirPlayCapabilities::AirPlayServiceName() const {
  return config_.device_name;
}

std::string AirPlayCapabilities::RaopServiceName() const {
  return device_id_plain_ + "@" + config_.device_name;
}

std::map<std::string, std::vector<uint8_t>>
AirPlayCapabilities::BuildAirPlayTxtMap() const {
  return {
      {"deviceid", ToBytes(device_id_colon_)},
      {"features", ToBytes(FeaturesHexString())},
      {"flags", ToBytes("0x4")},
      {"model", ToBytes(config_.model)},
      {"pi", ToBytes(kAirPlayPiUuid)},
      {"pk", ToBytes(pk_hex_)},
      {"pw", ToBytes("false")},
      {"srcvers", ToBytes(config_.source_version)},
      {"vv", ToBytes("2")},
  };
}

std::map<std::string, std::vector<uint8_t>>
AirPlayCapabilities::BuildRaopTxtMap() const {
  return {
      {"am", ToBytes(config_.model)}, {"ch", ToBytes("2")},
      {"cn", ToBytes("0,1,2,3")},     {"da", ToBytes("true")},
      {"et", ToBytes("0,3,5")},       {"ft", ToBytes(FeaturesHexString())},
      {"md", ToBytes("0,1,2")},       {"pk", ToBytes(pk_hex_)},
      {"pw", ToBytes("false")},       {"rhd", ToBytes("5.6.0.0")},
      {"sf", ToBytes("0x4")},         {"sr", ToBytes("44100")},
      {"ss", ToBytes("16")},          {"sv", ToBytes("false")},
      {"tp", ToBytes("UDP")},         {"txtvers", ToBytes("1")},
      {"vn", ToBytes("65537")},       {"vs", ToBytes(config_.source_version)},
      {"vv", ToBytes("2")},
  };
}

// static
std::vector<uint8_t> AirPlayCapabilities::EncodeTxtWire(
    const std::map<std::string, std::vector<uint8_t>>& txt) {
  std::vector<uint8_t> out;
  for (const auto& [k, v] : txt) {
    const size_t entry_len = k.size() + 1 + v.size();
    if (entry_len > 255) {
      continue;
    }
    out.push_back(static_cast<uint8_t>(entry_len));
    out.insert(out.end(), k.begin(), k.end());
    out.push_back('=');
    out.insert(out.end(), v.begin(), v.end());
  }
  return out;
}

std::vector<uint8_t> AirPlayCapabilities::BuildAirPlayTxtWire() const {
  return EncodeTxtWire(BuildAirPlayTxtMap());
}

std::vector<uint8_t> AirPlayCapabilities::BuildRaopTxtWire() const {
  return EncodeTxtWire(BuildRaopTxtMap());
}

PlistValue AirPlayCapabilities::BuildInfoPlist(bool include_txt_airplay,
                                               bool include_txt_raop,
                                               bool txt_only,
                                               double initial_volume_db) const {
  PlistValue root = PlistValue::MakeDict();
  if (include_txt_airplay) {
    root.Set("txtAirPlay", PlistValue::MakeData(BuildAirPlayTxtWire()));
  }
  if (include_txt_raop) {
    root.Set("txtRAOP", PlistValue::MakeData(BuildRaopTxtWire()));
  }
  if (txt_only) {
    return root;
  }

  root.Set("deviceID", PlistValue::MakeString(device_id_colon_));
  root.Set("macAddress", PlistValue::MakeString(device_id_colon_));
  root.Set("pk", PlistValue::MakeData(public_key_.data(), public_key_.size()));
  root.Set("features", PlistValue::MakeUint(features_u64()));
  root.Set("name", PlistValue::MakeString(config_.device_name));
  root.Set("pi", PlistValue::MakeString(kAirPlayPiUuid));
  root.Set("vv", PlistValue::MakeUint(2));
  root.Set("statusFlags", PlistValue::MakeUint(68));
  root.Set("keepAliveLowPower", PlistValue::MakeBool(true));
  root.Set("sourceVersion", PlistValue::MakeString(config_.source_version));
  root.Set("keepAliveSendStatsAsBody", PlistValue::MakeBool(true));
  root.Set("model", PlistValue::MakeString(config_.model));
  root.Set("initialVolume", PlistValue::MakeReal(initial_volume_db));

  PlistValue audio_latencies = PlistValue::MakeArray();
  for (uint64_t type : {uint64_t{100}, uint64_t{101}}) {
    PlistValue entry = PlistValue::MakeDict();
    entry.Set("type", PlistValue::MakeUint(type));
    entry.Set("audioType", PlistValue::MakeString("default"));
    entry.Set("inputLatencyMicros", PlistValue::MakeUint(0));
    entry.Set("outputLatencyMicros", PlistValue::MakeBool(false));
    audio_latencies.Append(std::move(entry));
  }
  root.Set("audioLatencies", std::move(audio_latencies));

  PlistValue audio_formats = PlistValue::MakeArray();
  for (uint64_t type : {uint64_t{100}, uint64_t{101}}) {
    PlistValue entry = PlistValue::MakeDict();
    entry.Set("type", PlistValue::MakeUint(type));
    entry.Set("audioInputFormats", PlistValue::MakeUint(0x3FFFFFCULL));
    entry.Set("audioOutputFormats", PlistValue::MakeUint(0x3FFFFFCULL));
    audio_formats.Append(std::move(entry));
  }
  root.Set("audioFormats", std::move(audio_formats));

  PlistValue displays = PlistValue::MakeArray();
  PlistValue d0 = PlistValue::MakeDict();
  d0.Set("uuid", PlistValue::MakeString(kDisplayUuid));
  d0.Set("widthPhysical", PlistValue::MakeUint(0));
  d0.Set("heightPhysical", PlistValue::MakeUint(0));
  d0.Set("width",
         PlistValue::MakeUint(static_cast<uint64_t>(config_.display_width)));
  d0.Set("height",
         PlistValue::MakeUint(static_cast<uint64_t>(config_.display_height)));
  d0.Set("widthPixels",
         PlistValue::MakeUint(static_cast<uint64_t>(config_.display_width)));
  d0.Set("heightPixels",
         PlistValue::MakeUint(static_cast<uint64_t>(config_.display_height)));
  d0.Set("rotation", PlistValue::MakeBool(false));
  const double refresh = config_.refresh_rate > 0
                             ? (1.0 / static_cast<double>(config_.refresh_rate))
                             : (1.0 / 60.0);
  d0.Set("refreshRate", PlistValue::MakeReal(refresh));
  d0.Set("maxFPS",
         PlistValue::MakeUint(static_cast<uint64_t>(config_.max_fps)));
  d0.Set("overscanned", PlistValue::MakeBool(config_.overscanned));
  d0.Set("features", PlistValue::MakeUint(14));
  displays.Append(std::move(d0));
  root.Set("displays", std::move(displays));

  return root;
}

}  // namespace airplay
}  // namespace cast
}  // namespace ave
