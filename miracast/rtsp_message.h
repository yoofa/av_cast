/*
 * rtsp_message.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_MIRACAST_RTSP_MESSAGE_H_
#define AV_CAST_MIRACAST_RTSP_MESSAGE_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/errors.h"

namespace ave {
namespace cast {
namespace miracast {

// Represents an RTSP/1.0 request or response message.
struct RtspMessage {
  enum class Type {
    kRequest = 0,
    kResponse,
  };

  Type type = Type::kRequest;

  // Request start-line fields.
  std::string method;
  std::string uri = "*";
  std::string version = "RTSP/1.0";

  // Response start-line fields.
  int status_code = 200;
  std::string reason_phrase = "OK";

  // Ordered headers; lookups are ASCII case-insensitive.
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;

  static RtspMessage MakeRequest(const std::string& method,
                                 const std::string& uri,
                                 int cseq);
  static RtspMessage MakeResponse(int status_code,
                                  const std::string& reason_phrase,
                                  int cseq);

  bool IsRequest() const { return type == Type::kRequest; }
  bool IsResponse() const { return type == Type::kResponse; }

  void SetHeader(const std::string& name, const std::string& value);
  std::optional<std::string> GetHeader(const std::string& name) const;
  bool HasHeader(const std::string& name) const;
  std::optional<int> GetCSeq() const;

  // Serializes to RTSP/1.0 wire bytes. Automatically emits Content-Length when
  // body is non-empty (or if Content-Length is already explicitly set).
  std::string Serialize() const;
};

// Incremental TCP stream framer for RTSP/1.0 messages.
class RtspMessageFramer {
 public:
  static constexpr size_t kMaxHeaderBytes = 16 * 1024;
  static constexpr size_t kMaxBodyBytes = 64 * 1024;

  RtspMessageFramer() = default;

  // Appends incoming bytes and extracts zero or more complete RtspMessages.
  // Returns OK on success (even if more bytes are needed), or BAD_VALUE on
  // protocol/framing error.
  status_t Feed(const uint8_t* data,
                size_t size,
                std::vector<RtspMessage>* out_messages);

  void Reset();

  size_t buffered_bytes() const { return buffer_.size(); }

 private:
  static status_t ParseHeaderBlock(const std::string& header_block,
                                   RtspMessage* out_message,
                                   size_t* out_content_length);

  std::string buffer_;
};

}  // namespace miracast
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_MIRACAST_RTSP_MESSAGE_H_
