/*
 * wfd_parameters.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_MIRACAST_WFD_WFD_PARAMETERS_H_
#define AV_CAST_MIRACAST_WFD_WFD_PARAMETERS_H_

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "av_cast/miracast/wfd/wfd_types.h"
#include "base/errors.h"

namespace ave {
namespace cast {
namespace miracast {

struct WfdNegotiatedVideo {
  uint8_t profile = 0;
  uint8_t level = 0;
  uint32_t cea_mask = 0;
  uint32_t vesa_mask = 0;
  uint32_t hh_mask = 0;
  WfdVideoMode mode;
};

struct WfdNegotiatedAudio {
  WfdAudioCodec codec = WfdAudioCodec::kUnknown;
  uint32_t modes = 0;
  uint8_t latency = 0;
  int sample_rate = 0;
  int channels = 0;
};

struct WfdClientRtpPorts {
  std::string profile = "RTP/AVP/UDP;unicast";
  uint16_t rtp_port0 = 0;
  uint16_t rtp_port1 = 0;
  std::string mode = "play";
};

// Parsed representation of WFD M4 / M5 / M13 SET_PARAMETER parameters.
struct WfdSessionParameters {
  std::string video_formats_raw;
  std::optional<WfdNegotiatedVideo> video;

  std::string audio_codecs_raw;
  std::optional<WfdNegotiatedAudio> audio;

  std::string presentation_url_0;
  std::string presentation_url_1;

  std::optional<WfdClientRtpPorts> client_rtp_ports;
  std::optional<WfdTriggerMethod> trigger_method;

  bool idr_request = false;
  bool standby = false;
  std::string route;
  std::string av_format_change_timing;

  // All raw key-value pairs encountered in order (for debugging / extensions).
  std::vector<std::pair<std::string, std::string>> raw_entries;
};

// Parsed RTSP Transport header fields for M6 SETUP response.
struct WfdTransportInfo {
  std::string transport_spec;
  uint16_t client_rtp_port = 0;
  uint16_t client_rtcp_port = 0;
  uint16_t server_rtp_port = 0;
  uint16_t server_rtcp_port = 0;
  std::string ssrc;
};

// Parsed RTSP Session header fields (`Session: <id>[;timeout=<sec>]`).
struct WfdSessionHeader {
  std::string session_id;
  int timeout_seconds = 60;
};

// Parses a WFD M3 GET_PARAMETER body (newline-separated parameter names).
std::vector<std::string> ParseWfdParameterNames(const std::string& body);

// Parses a WFD SET_PARAMETER (M4/M5/M13) text/parameters body into `out`.
// Existing fields in `out` that are not present in `body` are preserved,
// except transient trigger/flag fields (`trigger_method`, `idr_request`,
// `standby`) which are reset per parse call.
status_t ParseWfdSetParameters(const std::string& body,
                               WfdSessionParameters* out);

// Serializes key-value pairs to WFD `text/parameters` format.
// Entries with empty values serialize as `<key>\r\n` if `bare_when_empty` is
// true (e.g. `wfd_idr_request\r\n`), or `<key>: \r\n` otherwise.
std::string SerializeWfdParameters(
    const std::vector<std::pair<std::string, std::string>>& entries,
    bool bare_when_empty = true);

// Parses `wfd_client_rtp_ports` value (`RTP/AVP/UDP;unicast 19000 0
// mode=play`).
bool ParseWfdClientRtpPortsValue(const std::string& value,
                                 WfdClientRtpPorts* out);

// Parses RTSP `Transport:` header
// (`RTP/AVP/UDP;unicast;client_port=...;server_port=...`).
bool ParseRtspTransportHeader(const std::string& header, WfdTransportInfo* out);

// Parses RTSP `Session:` header (`12345678;timeout=60`).
bool ParseRtspSessionHeader(const std::string& header, WfdSessionHeader* out);

}  // namespace miracast
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_MIRACAST_WFD_WFD_PARAMETERS_H_
