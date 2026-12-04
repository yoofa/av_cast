/*
 * miracast_pipeline.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/miracast/miracast_pipeline.h"

#include <utility>

#include "base/logging.h"
#include "base/net/async_udp_socket.h"
#include "base/net/socket.h"
#include "base/net/socket_address.h"
#include "base/net/socket_thread.h"
#include "media/modules/mpeg2ts/ts_parser.h"

namespace ave {
namespace cast {
namespace miracast {

namespace {

constexpr size_t kRtpMinHeaderSize = 12;
constexpr uint8_t kRtpVersion = 2;
constexpr uint8_t kRtpPayloadTypeMp2t = 33;
constexpr size_t kTsPacketSize = 188;
constexpr uint8_t kTsSyncByte = 0x47;

struct ParsedRtpHeader {
  uint8_t payload_type = 0;
  uint16_t sequence_number = 0;
  size_t payload_offset = 0;
  size_t payload_size = 0;
};

bool ParseRtpHeader(const uint8_t* data, size_t size, ParsedRtpHeader* out) {
  if (!data || size < kRtpMinHeaderSize || !out) {
    return false;
  }
  const uint8_t version = (data[0] >> 6) & 0x03;
  if (version != kRtpVersion) {
    return false;
  }
  const bool padding = (data[0] & 0x20) != 0;
  const bool extension = (data[0] & 0x10) != 0;
  const uint8_t csrc_count = data[0] & 0x0F;

  size_t offset = kRtpMinHeaderSize + static_cast<size_t>(csrc_count) * 4;
  if (offset > size) {
    return false;
  }
  if (extension) {
    if (offset + 4 > size) {
      return false;
    }
    const uint16_t ext_words = static_cast<uint16_t>(
        (static_cast<uint16_t>(data[offset + 2]) << 8) | data[offset + 3]);
    offset += 4 + static_cast<size_t>(ext_words) * 4;
    if (offset > size) {
      return false;
    }
  }

  size_t payload_end = size;
  if (padding) {
    const uint8_t pad_len = data[size - 1];
    if (pad_len == 0 || offset + pad_len > size) {
      return false;
    }
    payload_end -= pad_len;
  }

  out->payload_type = data[1] & 0x7F;
  out->sequence_number =
      static_cast<uint16_t>((static_cast<uint16_t>(data[2]) << 8) | data[3]);
  out->payload_offset = offset;
  out->payload_size = payload_end - offset;
  return true;
}

}  // namespace

MiracastPipeline::MiracastPipeline(const MiracastPipelineConfig& config)
    : config_(config) {
  if (config_.media_thread) {
    media_thread_ = config_.media_thread;
  } else {
    owned_thread_ = std::make_unique<base::net::SocketThread>();
    owned_thread_->Start();
    media_thread_ = owned_thread_.get();
  }
}

MiracastPipeline::~MiracastPipeline() {
  Stop();
  if (owned_thread_) {
    owned_thread_->Stop();
    owned_thread_.reset();
  }
}

void MiracastPipeline::RunOnMediaThreadSync(std::function<void()> task) {
  if (!media_thread_) {
    return;
  }
  if (media_thread_->IsCurrent()) {
    task();
  } else {
    media_thread_->Invoke(std::move(task));
  }
}

void MiracastPipeline::SetListener(Listener* listener) {
  RunOnMediaThreadSync([this, listener]() { listener_ = listener; });
}

status_t MiracastPipeline::Start() {
  if (!media_thread_) {
    return NO_INIT;
  }

  status_t result = OK;
  RunOnMediaThreadSync([this, &result]() {
    if (udp_socket_) {
      result = OK;
      return;
    }

    base::net::Socket* raw_socket =
        media_thread_->socket_server()->CreateSocket(AF_INET, SOCK_DGRAM);
    if (!raw_socket) {
      AVE_LOG(LS_ERROR) << "MiracastPipeline: failed to create UDP socket";
      result = UNKNOWN_ERROR;
      return;
    }

    base::net::SocketAddress bind_addr("0.0.0.0", config_.rtp_port);
    udp_socket_.reset(base::net::AsyncUDPSocket::Create(raw_socket, bind_addr));
    if (!udp_socket_) {
      AVE_LOG(LS_ERROR) << "MiracastPipeline: failed to bind UDP port "
                        << config_.rtp_port;
      result = FAILED_TRANSACTION;
      return;
    }

    if (config_.udp_recv_buffer_bytes > 0) {
      udp_socket_->SetOption(base::net::PacketSocketOption::kRecvBuf,
                             config_.udp_recv_buffer_bytes);
    }

    udp_socket_->SignalReadPacket.connect(this, &MiracastPipeline::OnUdpRead);
    udp_socket_->SignalClose.connect(this, &MiracastPipeline::OnUdpClose);

    ts_parser_ = std::make_unique<media::mpeg2ts::TSParser>();
    has_last_seq_ = false;
    last_seq_ = 0;
    video_format_reported_ = false;
    audio_format_reported_ = false;

    const uint16_t bound_port = udp_socket_->GetLocalAddress().port();
    {
      std::lock_guard<std::mutex> lock(stats_mutex_);
      stats_ = {};
      stats_.local_rtp_port = bound_port;
      running_ = true;
    }

    AVE_LOG(LS_INFO) << "MiracastPipeline: listening for RTP/MP2T on UDP port "
                     << bound_port;
    result = OK;
  });
  return result;
}

void MiracastPipeline::Stop() {
  if (!media_thread_) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    if (!running_) {
      return;
    }
  }
  RunOnMediaThreadSync([this]() {
    if (udp_socket_) {
      udp_socket_->SignalReadPacket.disconnect(this);
      udp_socket_->SignalClose.disconnect(this);
      udp_socket_->Close();
      udp_socket_.reset();
    }
    if (ts_parser_) {
      ts_parser_->SignalEOS(media::ERROR_END_OF_STREAM);
      ts_parser_.reset();
    }
    has_last_seq_ = false;
    last_seq_ = 0;
    video_format_reported_ = false;
    audio_format_reported_ = false;

    {
      std::lock_guard<std::mutex> lock(stats_mutex_);
      running_ = false;
      stats_.local_rtp_port = 0;
    }
  });
}

bool MiracastPipeline::IsRunning() const {
  std::lock_guard<std::mutex> lock(stats_mutex_);
  return running_;
}

uint16_t MiracastPipeline::local_rtp_port() const {
  std::lock_guard<std::mutex> lock(stats_mutex_);
  return stats_.local_rtp_port;
}

MiracastMediaStats MiracastPipeline::GetStats() const {
  std::lock_guard<std::mutex> lock(stats_mutex_);
  return stats_;
}

status_t MiracastPipeline::FeedRtpPacket(const uint8_t* data, size_t size) {
  if (!data || size == 0) {
    return BAD_VALUE;
  }
  status_t res = OK;
  RunOnMediaThreadSync([this, data, size, &res]() {
    if (!ts_parser_) {
      ts_parser_ = std::make_unique<media::mpeg2ts::TSParser>();
    }
    res = ProcessDatagramOnThread(data, size);
  });
  return res;
}

void MiracastPipeline::OnUdpRead(base::net::AsyncPacketSocket* /*socket*/,
                                 const uint8_t* data,
                                 size_t size,
                                 const base::net::SocketAddress& /*remote*/,
                                 int64_t /*timestamp_us*/) {
  ProcessDatagramOnThread(data, size);
}

void MiracastPipeline::OnUdpClose(base::net::AsyncPacketSocket* /*socket*/,
                                  int32_t error) {
  AVE_LOG(LS_WARNING) << "MiracastPipeline: UDP socket closed error=" << error;
  if (listener_ && error != 0) {
    listener_->OnPipelineError(FAILED_TRANSACTION);
  }
}

status_t MiracastPipeline::ProcessDatagramOnThread(const uint8_t* data,
                                                   size_t size) {
  if (!data || size == 0 || !ts_parser_) {
    return BAD_VALUE;
  }

  {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    stats_.bytes_received += size;
  }

  // Raw MPEG-2 TS fallback (some tools send raw 188B TS packets over UDP).
  if (size >= kTsPacketSize && (size % kTsPacketSize) == 0 &&
      data[0] == kTsSyncByte) {
    FeedTsPayloadOnThread(data, size);
    return OK;
  }

  ParsedRtpHeader rtp;
  if (!ParseRtpHeader(data, size, &rtp)) {
    return BAD_VALUE;
  }

  if (rtp.payload_type != kRtpPayloadTypeMp2t) {
    // Ignore non-MP2T packets (e.g. RTCP muxed or keepalive probes).
    return OK;
  }

  uint32_t lost_packets = 0;
  if (has_last_seq_) {
    const uint16_t expected = static_cast<uint16_t>(last_seq_ + 1);
    const uint16_t diff = static_cast<uint16_t>(rtp.sequence_number - expected);
    if (diff > 0 && diff < 0x8000) {
      lost_packets = diff;
      last_seq_ = rtp.sequence_number;
    } else if (diff == 0) {
      last_seq_ = rtp.sequence_number;
    }
    // If diff >= 0x8000, this is an old/reordered packet; don't advance
    // last_seq_.
  } else {
    has_last_seq_ = true;
    last_seq_ = rtp.sequence_number;
  }

  {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    stats_.rtp_packets_received += 1;
    stats_.rtp_packets_lost += lost_packets;
  }

  if (lost_packets > 0 && listener_) {
    AVE_LOG(LS_WARNING) << "MiracastPipeline: detected RTP packet loss ("
                        << lost_packets << " packets)";
    listener_->OnPacketLoss(lost_packets);
  }

  if (rtp.payload_size > 0) {
    FeedTsPayloadOnThread(data + rtp.payload_offset, rtp.payload_size);
  }
  return OK;
}

void MiracastPipeline::FeedTsPayloadOnThread(const uint8_t* payload,
                                             size_t size) {
  size_t offset = 0;
  uint64_t parsed_count = 0;

  while (offset + kTsPacketSize <= size) {
    if (payload[offset] != kTsSyncByte) {
      // Resynchronize to next 0x47 byte if payload is misaligned.
      ++offset;
      continue;
    }

    const uint8_t* pkt = payload + offset;
    if (listener_) {
      listener_->OnTsPacket(pkt, kTsPacketSize);
    }

    ts_parser_->FeedTSPacket(pkt, kTsPacketSize);
    ++parsed_count;
    offset += kTsPacketSize;
  }

  if (parsed_count > 0) {
    {
      std::lock_guard<std::mutex> lock(stats_mutex_);
      stats_.ts_packets_parsed += parsed_count;
    }
    DrainDemuxedFramesOnThread();
  }
}

void MiracastPipeline::DrainDemuxedFramesOnThread() {
  if (!ts_parser_) {
    return;
  }

  // Drain video access units without ever blocking on PacketSource.
  auto video_source = ts_parser_->GetSource(media::mpeg2ts::TSParser::VIDEO);
  if (video_source) {
    auto fmt = video_source->GetFormat();
    if (fmt && (!video_format_reported_ ||
                (fmt->width() > 0 && fmt->width() != stats_.video_width) ||
                (fmt->height() > 0 && fmt->height() != stats_.video_height) ||
                (!fmt->mime().empty() && fmt->mime() != stats_.video_mime))) {
      const bool has_real_info =
          fmt->width() > 0 || fmt->height() > 0 || !fmt->mime().empty();
      if (has_real_info) {
        video_format_reported_ = true;
        {
          std::lock_guard<std::mutex> lock(stats_mutex_);
          stats_.video_width = fmt->width();
          stats_.video_height = fmt->height();
          stats_.video_mime = fmt->mime();
        }
        if (listener_) {
          listener_->OnVideoFormatChanged(fmt);
        }
      }
    }

    status_t final_res = OK;
    while (video_source->HasBufferAvailable(&final_res)) {
      std::shared_ptr<media::MediaFrame> frame;
      status_t err = video_source->DequeueAccessUnit(frame);
      if (err == OK && frame) {
        {
          std::lock_guard<std::mutex> lock(stats_mutex_);
          stats_.video_frames_demuxed += 1;
        }
        if (listener_) {
          listener_->OnVideoFrame(frame);
        }
      } else if (err == media::INFO_DISCONTINUITY) {
        video_format_reported_ = false;
      } else {
        break;
      }
    }
  }

  // Drain audio access units without blocking.
  auto audio_source = ts_parser_->GetSource(media::mpeg2ts::TSParser::AUDIO);
  if (audio_source) {
    auto fmt = audio_source->GetFormat();
    if (fmt && (!audio_format_reported_ ||
                (!fmt->mime().empty() && fmt->mime() != stats_.audio_mime))) {
      const bool has_real_info =
          !fmt->mime().empty() ||
          (fmt->sample_rate() > 0 && fmt->sample_rate() < 1000000);
      if (has_real_info) {
        audio_format_reported_ = true;
        {
          std::lock_guard<std::mutex> lock(stats_mutex_);
          stats_.audio_mime = fmt->mime();
        }
        if (listener_) {
          listener_->OnAudioFormatChanged(fmt);
        }
      }
    }

    status_t final_res = OK;
    while (audio_source->HasBufferAvailable(&final_res)) {
      std::shared_ptr<media::MediaFrame> frame;
      status_t err = audio_source->DequeueAccessUnit(frame);
      if (err == OK && frame) {
        {
          std::lock_guard<std::mutex> lock(stats_mutex_);
          stats_.audio_frames_demuxed += 1;
        }
        if (listener_) {
          listener_->OnAudioFrame(frame);
        }
      } else if (err == media::INFO_DISCONTINUITY) {
        audio_format_reported_ = false;
      } else {
        break;
      }
    }
  }
}

}  // namespace miracast
}  // namespace cast
}  // namespace ave
