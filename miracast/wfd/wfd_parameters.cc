/*
 * wfd_parameters.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/miracast/wfd/wfd_parameters.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>

#include "av_cast/miracast/wfd/wfd_capabilities.h"

namespace ave {
namespace cast {
namespace miracast {

namespace {

std::string Trim(const std::string& s) {
  size_t start = 0;
  while (start < s.size() &&
         std::isspace(static_cast<unsigned char>(s[start]))) {
    ++start;
  }
  size_t end = s.size();
  while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
    --end;
  }
  return s.substr(start, end - start);
}

std::string ToLower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return s;
}

bool ParseHexU32(const std::string& token, uint32_t* out) {
  if (token.empty() || !out) {
    return false;
  }
  char* end = nullptr;
  unsigned long val = std::strtoul(token.c_str(), &end, 16);
  if (end == token.c_str() || *end != '\0') {
    return false;
  }
  *out = static_cast<uint32_t>(val);
  return true;
}

bool ParseDecU16(const std::string& token, uint16_t* out) {
  if (token.empty() || !out) {
    return false;
  }
  char* end = nullptr;
  unsigned long val = std::strtoul(token.c_str(), &end, 10);
  if (end == token.c_str() || *end != '\0' || val > 65535UL) {
    return false;
  }
  *out = static_cast<uint16_t>(val);
  return true;
}

bool ParsePortRange(const std::string& range,
                    uint16_t* first_port,
                    uint16_t* second_port) {
  const size_t dash = range.find('-');
  if (dash == std::string::npos) {
    uint16_t p = 0;
    if (!ParseDecU16(Trim(range), &p)) {
      return false;
    }
    *first_port = p;
    *second_port = 0;
    return true;
  }
  uint16_t p0 = 0;
  uint16_t p1 = 0;
  if (!ParseDecU16(Trim(range.substr(0, dash)), &p0) ||
      !ParseDecU16(Trim(range.substr(dash + 1)), &p1)) {
    return false;
  }
  *first_port = p0;
  *second_port = p1;
  return true;
}

std::optional<WfdNegotiatedVideo> ParseVideoFormatsValue(
    const std::string& value) {
  if (ToLower(value) == "none") {
    return std::nullopt;
  }
  // Format: <native> <pref> <profile> <level> <cea> <vesa> <hh> ...
  std::istringstream iss(value);
  std::string native_s, pref_s, profile_s, level_s, cea_s, vesa_s, hh_s;
  if (!(iss >> native_s >> pref_s >> profile_s >> level_s >> cea_s >> vesa_s >>
        hh_s)) {
    return std::nullopt;
  }
  uint32_t profile = 0, level = 0, cea = 0, vesa = 0, hh = 0;
  if (!ParseHexU32(profile_s, &profile) || !ParseHexU32(level_s, &level) ||
      !ParseHexU32(cea_s, &cea) || !ParseHexU32(vesa_s, &vesa) ||
      !ParseHexU32(hh_s, &hh)) {
    return std::nullopt;
  }
  WfdNegotiatedVideo video;
  video.profile = static_cast<uint8_t>(profile);
  video.level = static_cast<uint8_t>(level);
  video.cea_mask = cea;
  video.vesa_mask = vesa;
  video.hh_mask = hh;
  video.mode = DecodeWfdVideoMode(cea, vesa, hh);
  return video;
}

std::optional<WfdNegotiatedAudio> ParseAudioCodecsValue(
    const std::string& value) {
  if (ToLower(value) == "none") {
    return std::nullopt;
  }
  // Take first entry if comma-separated.
  std::string first = value;
  const size_t comma = first.find(',');
  if (comma != std::string::npos) {
    first = first.substr(0, comma);
  }
  std::istringstream iss(first);
  std::string codec_s, modes_s, latency_s;
  if (!(iss >> codec_s >> modes_s >> latency_s)) {
    return std::nullopt;
  }
  uint32_t modes = 0, latency = 0;
  if (!ParseHexU32(modes_s, &modes) || !ParseHexU32(latency_s, &latency)) {
    return std::nullopt;
  }

  WfdNegotiatedAudio audio;
  const std::string lower_codec = ToLower(codec_s);
  if (lower_codec == "lpcm") {
    audio.codec = WfdAudioCodec::kLpcm;
    audio.channels = 2;
    audio.sample_rate =
        (modes & wfd_audio_modes::kLpcm48kHz2Ch) ? 48000 : 44100;
  } else if (lower_codec == "aac") {
    audio.codec = WfdAudioCodec::kAac;
    audio.sample_rate = 48000;
    if (modes & wfd_audio_modes::kAac48kHz8Ch) {
      audio.channels = 8;
    } else if (modes & wfd_audio_modes::kAac48kHz6Ch) {
      audio.channels = 6;
    } else if (modes & wfd_audio_modes::kAac48kHz4Ch) {
      audio.channels = 4;
    } else {
      audio.channels = 2;
    }
  } else if (lower_codec == "ac3") {
    audio.codec = WfdAudioCodec::kAc3;
    audio.sample_rate = 48000;
    if (modes & wfd_audio_modes::kAc3_48kHz6Ch) {
      audio.channels = 6;
    } else if (modes & wfd_audio_modes::kAc3_48kHz4Ch) {
      audio.channels = 4;
    } else {
      audio.channels = 2;
    }
  } else {
    audio.codec = WfdAudioCodec::kUnknown;
  }
  audio.modes = modes;
  audio.latency = static_cast<uint8_t>(latency);
  return audio;
}

std::optional<WfdTriggerMethod> ParseTriggerMethod(const std::string& value) {
  const std::string lower = ToLower(Trim(value));
  if (lower == "setup") {
    return WfdTriggerMethod::kSetup;
  }
  if (lower == "pause") {
    return WfdTriggerMethod::kPause;
  }
  if (lower == "teardown") {
    return WfdTriggerMethod::kTeardown;
  }
  if (lower == "play") {
    return WfdTriggerMethod::kPlay;
  }
  return std::nullopt;
}

}  // namespace

std::vector<std::string> ParseWfdParameterNames(const std::string& body) {
  std::vector<std::string> names;
  std::istringstream iss(body);
  std::string line;
  while (std::getline(iss, line)) {
    std::string trimmed = Trim(line);
    if (trimmed.empty()) {
      continue;
    }
    // Strip optional trailing colon if a Source sends "wfd_foo:".
    if (trimmed.back() == ':') {
      trimmed.pop_back();
      trimmed = Trim(trimmed);
    }
    if (!trimmed.empty()) {
      names.push_back(trimmed);
    }
  }
  return names;
}

status_t ParseWfdSetParameters(const std::string& body,
                               WfdSessionParameters* out) {
  if (!out) {
    return BAD_VALUE;
  }

  // Reset per-request transient flags/triggers while keeping negotiated state.
  out->trigger_method.reset();
  out->idr_request = false;
  out->standby = false;
  out->raw_entries.clear();

  std::istringstream iss(body);
  std::string line;
  while (std::getline(iss, line)) {
    const std::string trimmed = Trim(line);
    if (trimmed.empty()) {
      continue;
    }
    std::string key;
    std::string value;
    const size_t colon = trimmed.find(':');
    if (colon == std::string::npos) {
      key = trimmed;
    } else {
      key = Trim(trimmed.substr(0, colon));
      value = Trim(trimmed.substr(colon + 1));
    }
    if (key.empty()) {
      continue;
    }
    out->raw_entries.emplace_back(key, value);

    if (key == "wfd_video_formats") {
      out->video_formats_raw = value;
      out->video = ParseVideoFormatsValue(value);
    } else if (key == "wfd_audio_codecs") {
      out->audio_codecs_raw = value;
      out->audio = ParseAudioCodecsValue(value);
    } else if (key == "wfd_presentation_URL") {
      std::istringstream url_iss(value);
      std::string url0, url1;
      url_iss >> url0 >> url1;
      out->presentation_url_0 = (ToLower(url0) == "none") ? "" : url0;
      out->presentation_url_1 = (ToLower(url1) == "none") ? "" : url1;
    } else if (key == "wfd_client_rtp_ports") {
      WfdClientRtpPorts ports;
      if (ParseWfdClientRtpPortsValue(value, &ports)) {
        out->client_rtp_ports = ports;
      }
    } else if (key == "wfd_trigger_method") {
      out->trigger_method = ParseTriggerMethod(value);
    } else if (key == "wfd_idr_request") {
      out->idr_request = true;
    } else if (key == "wfd_standby") {
      out->standby = true;
    } else if (key == "wfd_route") {
      out->route = value;
    } else if (key == "wfd_av_format_change_timing") {
      out->av_format_change_timing = value;
    }
  }
  return OK;
}

std::string SerializeWfdParameters(
    const std::vector<std::pair<std::string, std::string>>& entries,
    bool bare_when_empty) {
  std::ostringstream oss;
  for (const auto& [key, value] : entries) {
    if (value.empty() && bare_when_empty) {
      oss << key << "\r\n";
    } else {
      oss << key << ": " << value << "\r\n";
    }
  }
  return oss.str();
}

bool ParseWfdClientRtpPortsValue(const std::string& value,
                                 WfdClientRtpPorts* out) {
  if (!out) {
    return false;
  }
  std::istringstream iss(value);
  std::string profile, p0_s, p1_s, mode_s;
  if (!(iss >> profile >> p0_s >> p1_s)) {
    return false;
  }
  iss >> mode_s;
  uint16_t p0 = 0, p1 = 0;
  if (!ParseDecU16(p0_s, &p0) || !ParseDecU16(p1_s, &p1)) {
    return false;
  }
  out->profile = profile;
  out->rtp_port0 = p0;
  out->rtp_port1 = p1;
  if (mode_s.rfind("mode=", 0) == 0) {
    out->mode = mode_s.substr(5);
  } else if (!mode_s.empty()) {
    out->mode = mode_s;
  }
  return true;
}

bool ParseRtspTransportHeader(const std::string& header,
                              WfdTransportInfo* out) {
  if (!out || header.empty()) {
    return false;
  }
  WfdTransportInfo info;
  info.transport_spec = Trim(header);

  std::istringstream iss(header);
  std::string part;
  while (std::getline(iss, part, ';')) {
    const std::string token = Trim(part);
    const size_t eq = token.find('=');
    if (eq == std::string::npos) {
      continue;
    }
    const std::string k = ToLower(Trim(token.substr(0, eq)));
    const std::string v = Trim(token.substr(eq + 1));
    if (k == "client_port") {
      ParsePortRange(v, &info.client_rtp_port, &info.client_rtcp_port);
    } else if (k == "server_port") {
      ParsePortRange(v, &info.server_rtp_port, &info.server_rtcp_port);
    } else if (k == "ssrc") {
      info.ssrc = v;
    }
  }
  *out = info;
  return true;
}

bool ParseRtspSessionHeader(const std::string& header, WfdSessionHeader* out) {
  if (!out) {
    return false;
  }
  const std::string trimmed = Trim(header);
  if (trimmed.empty()) {
    return false;
  }

  WfdSessionHeader parsed;
  const size_t semi = trimmed.find(';');
  parsed.session_id =
      Trim(semi == std::string::npos ? trimmed : trimmed.substr(0, semi));
  if (parsed.session_id.empty()) {
    return false;
  }

  if (semi != std::string::npos) {
    std::istringstream iss(trimmed.substr(semi + 1));
    std::string part;
    while (std::getline(iss, part, ';')) {
      const std::string token = Trim(part);
      const size_t eq = token.find('=');
      if (eq == std::string::npos) {
        continue;
      }
      const std::string k = ToLower(Trim(token.substr(0, eq)));
      const std::string v = Trim(token.substr(eq + 1));
      if (k == "timeout") {
        char* end = nullptr;
        long sec = std::strtol(v.c_str(), &end, 10);
        if (end != v.c_str() && *end == '\0' && sec > 0 && sec <= 3600) {
          parsed.timeout_seconds = static_cast<int>(sec);
        }
      }
    }
  }

  *out = parsed;
  return true;
}

}  // namespace miracast
}  // namespace cast
}  // namespace ave
