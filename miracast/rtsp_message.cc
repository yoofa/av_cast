/*
 * rtsp_message.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/miracast/rtsp_message.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>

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

bool EqualsIgnoreCase(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

bool ParseIntStrict(const std::string& s, int* out) {
  const std::string trimmed = Trim(s);
  if (trimmed.empty() || !out) {
    return false;
  }
  char* end = nullptr;
  long val = std::strtol(trimmed.c_str(), &end, 10);
  if (end == trimmed.c_str() || *end != '\0') {
    return false;
  }
  *out = static_cast<int>(val);
  return true;
}

}  // namespace

// static
RtspMessage RtspMessage::MakeRequest(const std::string& method,
                                     const std::string& uri,
                                     int cseq) {
  RtspMessage msg;
  msg.type = Type::kRequest;
  msg.method = method;
  msg.uri = uri.empty() ? "*" : uri;
  msg.version = "RTSP/1.0";
  msg.SetHeader("CSeq", std::to_string(cseq));
  return msg;
}

// static
RtspMessage RtspMessage::MakeResponse(int status_code,
                                      const std::string& reason_phrase,
                                      int cseq) {
  RtspMessage msg;
  msg.type = Type::kResponse;
  msg.version = "RTSP/1.0";
  msg.status_code = status_code;
  msg.reason_phrase = reason_phrase;
  msg.SetHeader("CSeq", std::to_string(cseq));
  return msg;
}

void RtspMessage::SetHeader(const std::string& name, const std::string& value) {
  for (auto& [k, v] : headers) {
    if (EqualsIgnoreCase(k, name)) {
      v = value;
      return;
    }
  }
  headers.emplace_back(name, value);
}

std::optional<std::string> RtspMessage::GetHeader(
    const std::string& name) const {
  for (const auto& [k, v] : headers) {
    if (EqualsIgnoreCase(k, name)) {
      return v;
    }
  }
  return std::nullopt;
}

bool RtspMessage::HasHeader(const std::string& name) const {
  return GetHeader(name).has_value();
}

std::optional<int> RtspMessage::GetCSeq() const {
  auto val = GetHeader("CSeq");
  if (!val) {
    return std::nullopt;
  }
  int cseq = 0;
  if (!ParseIntStrict(*val, &cseq)) {
    return std::nullopt;
  }
  return cseq;
}

std::string RtspMessage::Serialize() const {
  std::ostringstream oss;
  if (type == Type::kRequest) {
    oss << method << " " << uri << " " << version << "\r\n";
  } else {
    oss << version << " " << status_code << " " << reason_phrase << "\r\n";
  }

  bool has_content_length = false;
  for (const auto& [k, v] : headers) {
    if (EqualsIgnoreCase(k, "Content-Length")) {
      has_content_length = true;
      oss << "Content-Length: " << body.size() << "\r\n";
    } else {
      oss << k << ": " << v << "\r\n";
    }
  }
  if (!body.empty() && !has_content_length) {
    oss << "Content-Length: " << body.size() << "\r\n";
  }
  oss << "\r\n";
  if (!body.empty()) {
    oss << body;
  }
  return oss.str();
}

void RtspMessageFramer::Reset() {
  buffer_.clear();
}

status_t RtspMessageFramer::Feed(const uint8_t* data,
                                 size_t size,
                                 std::vector<RtspMessage>* out_messages) {
  if (!out_messages) {
    return BAD_VALUE;
  }
  if (data && size > 0) {
    buffer_.append(reinterpret_cast<const char*>(data), size);
  }

  while (!buffer_.empty()) {
    // Discard any leading empty CRLF keep-alive padding before start-line.
    size_t leading = 0;
    while (leading < buffer_.size() &&
           (buffer_[leading] == '\r' || buffer_[leading] == '\n')) {
      ++leading;
    }
    if (leading > 0) {
      buffer_.erase(0, leading);
      if (buffer_.empty()) {
        break;
      }
    }

    size_t header_end = buffer_.find("\r\n\r\n");
    size_t sep_len = 4;
    if (header_end == std::string::npos) {
      const size_t lf_end = buffer_.find("\n\n");
      if (lf_end != std::string::npos) {
        header_end = lf_end;
        sep_len = 2;
      }
    }

    if (header_end == std::string::npos) {
      if (buffer_.size() > kMaxHeaderBytes) {
        buffer_.clear();
        return BAD_VALUE;
      }
      break;
    }

    if (header_end > kMaxHeaderBytes) {
      buffer_.clear();
      return BAD_VALUE;
    }

    RtspMessage msg;
    size_t content_length = 0;
    status_t err =
        ParseHeaderBlock(buffer_.substr(0, header_end), &msg, &content_length);
    if (err != OK) {
      buffer_.clear();
      return err;
    }

    if (content_length > kMaxBodyBytes) {
      buffer_.clear();
      return BAD_VALUE;
    }

    const size_t total_len = header_end + sep_len + content_length;
    if (buffer_.size() < total_len) {
      // Wait for remaining body bytes.
      break;
    }

    if (content_length > 0) {
      msg.body = buffer_.substr(header_end + sep_len, content_length);
    }
    buffer_.erase(0, total_len);
    out_messages->push_back(std::move(msg));
  }

  return OK;
}

// static
status_t RtspMessageFramer::ParseHeaderBlock(const std::string& header_block,
                                             RtspMessage* out_message,
                                             size_t* out_content_length) {
  std::istringstream iss(header_block);
  std::string start_line;
  if (!std::getline(iss, start_line)) {
    return BAD_VALUE;
  }
  start_line = Trim(start_line);
  if (start_line.empty()) {
    return BAD_VALUE;
  }

  RtspMessage msg;
  if (start_line.rfind("RTSP/", 0) == 0) {
    // Response: RTSP/1.0 200 OK
    msg.type = RtspMessage::Type::kResponse;
    std::istringstream sl(start_line);
    std::string code_str;
    if (!(sl >> msg.version >> code_str)) {
      return BAD_VALUE;
    }
    if (!ParseIntStrict(code_str, &msg.status_code) || msg.status_code < 100 ||
        msg.status_code > 599) {
      return BAD_VALUE;
    }
    std::string rest;
    std::getline(sl, rest);
    msg.reason_phrase = Trim(rest);
  } else {
    // Request: METHOD URI RTSP/1.0
    msg.type = RtspMessage::Type::kRequest;
    std::istringstream sl(start_line);
    if (!(sl >> msg.method >> msg.uri >> msg.version)) {
      return BAD_VALUE;
    }
    if (msg.version.rfind("RTSP/", 0) != 0) {
      return BAD_VALUE;
    }
  }

  size_t content_length = 0;
  std::string line;
  while (std::getline(iss, line)) {
    line = Trim(line);
    if (line.empty()) {
      continue;
    }
    const size_t colon = line.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    const std::string name = Trim(line.substr(0, colon));
    const std::string value = Trim(line.substr(colon + 1));
    if (name.empty()) {
      continue;
    }
    msg.headers.emplace_back(name, value);
    if (EqualsIgnoreCase(name, "Content-Length")) {
      int cl = 0;
      if (!ParseIntStrict(value, &cl) || cl < 0) {
        return BAD_VALUE;
      }
      content_length = static_cast<size_t>(cl);
    }
  }

  *out_message = std::move(msg);
  *out_content_length = content_length;
  return OK;
}

}  // namespace miracast
}  // namespace cast
}  // namespace ave
