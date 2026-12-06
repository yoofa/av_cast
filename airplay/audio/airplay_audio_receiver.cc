/*
 * airplay_audio_receiver.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/airplay/audio/airplay_audio_receiver.h"

#include <sys/socket.h>

#include <cstring>
#include <utility>

#include "base/logging.h"

namespace ave {
namespace cast {
namespace airplay {

namespace {

constexpr size_t kRtpHeaderSize = 12;
constexpr std::array<uint8_t, 4> kAacEldNoDataMarker = {0x00, 0x68, 0x34, 0x00};

uint16_t ReadBe16(const uint8_t* p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8U) |
                               static_cast<uint16_t>(p[1]));
}

uint32_t ReadBe32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24U) |
         (static_cast<uint32_t>(p[1]) << 16U) |
         (static_cast<uint32_t>(p[2]) << 8U) | static_cast<uint32_t>(p[3]);
}

int16_t SeqDiff(uint16_t a, uint16_t b) {
  return static_cast<int16_t>(static_cast<uint16_t>(a - b));
}

std::vector<uint8_t> BuildAlacMagicCookie(uint32_t frame_length,
                                          uint32_t sample_rate,
                                          uint8_t channels) {
  // 24-byte ALACSpecificConfig
  std::vector<uint8_t> cookie(24, 0);
  cookie[0] = static_cast<uint8_t>((frame_length >> 24U) & 0xFFU);
  cookie[1] = static_cast<uint8_t>((frame_length >> 16U) & 0xFFU);
  cookie[2] = static_cast<uint8_t>((frame_length >> 8U) & 0xFFU);
  cookie[3] = static_cast<uint8_t>(frame_length & 0xFFU);
  cookie[4] = 0;   // compatibleVersion
  cookie[5] = 16;  // bitDepth
  cookie[6] = 40;  // pb
  cookie[7] = 10;  // mb
  cookie[8] = 14;  // kb
  cookie[9] = channels;
  cookie[10] = 0x00;  // maxRun BE16 = 255
  cookie[11] = 0xFF;
  // maxFrameBytes [12..15] = 0, avgBitRate [16..19] = 0
  cookie[20] = static_cast<uint8_t>((sample_rate >> 24U) & 0xFFU);
  cookie[21] = static_cast<uint8_t>((sample_rate >> 16U) & 0xFFU);
  cookie[22] = static_cast<uint8_t>((sample_rate >> 8U) & 0xFFU);
  cookie[23] = static_cast<uint8_t>(sample_rate & 0xFFU);
  return cookie;
}

}  // namespace

AirPlayAudioReceiver::AirPlayAudioReceiver(
    base::net::SocketThread* io_thread,
    std::unique_ptr<base::TaskRunner> rx_runner,
    const AirPlayAudioConfig& config,
    const AirPlayTiming* timing,
    Callbacks callbacks)
    : io_thread_(io_thread),
      config_(config),
      timing_(timing),
      callbacks_(std::move(callbacks)),
      alive_(std::make_shared<std::atomic<bool>>(true)),
      rx_runner_(std::move(rx_runner)) {}

AirPlayAudioReceiver::~AirPlayAudioReceiver() {
  Stop();
}

status_t AirPlayAudioReceiver::Start(
    const base::net::SocketAddress& remote_control_addr,
    uint16_t preferred_data_port,
    uint16_t preferred_control_port) {
  if (running_.load(std::memory_order_acquire)) {
    return OK;
  }
  if (io_thread_ == nullptr || rx_runner_ == nullptr) {
    return BAD_VALUE;
  }

  if (config_.encrypted) {
    const status_t status = decryptor_.Init(config_.aes_key, config_.aes_iv);
    if (status != OK) {
      return status;
    }
  }

  alive_->store(true, std::memory_order_release);

  RaopControl::Callbacks ctrl_cbs;
  ctrl_cbs.on_sync = [this](const RaopSyncInfo& sync) {
    have_sync_ = true;
    sync_rtp_ts_ = sync.sync_rtp_timestamp;
    sync_local_us_ =
        (timing_ != nullptr)
            ? timing_->ConvertRemoteNtpToLocalUs(sync.remote_ntp_q32, false)
            : static_cast<int64_t>(AirPlayTiming::NowMonotonicUs());
  };
  ctrl_cbs.on_resent_packet = [this](const uint8_t* rtp_pkt, size_t size) {
    ProcessRtpPacket(rtp_pkt, size, /*is_resent=*/true);
  };

  control_ = std::make_unique<RaopControl>(io_thread_, rx_runner_.get(),
                                           std::move(ctrl_cbs));
  status_t status =
      control_->Start(remote_control_addr, preferred_control_port);
  if (status != OK) {
    control_.reset();
    return status;
  }

  status_t bind_status = OK;
  uint16_t bound_port = 0;

  io_thread_->Invoke([this, preferred_data_port, &bind_status, &bound_port]() {
    base::net::Socket* raw_sock =
        io_thread_->socket_server()->CreateSocket(AF_INET, SOCK_DGRAM);
    if (raw_sock == nullptr) {
      bind_status = NO_MEMORY;
      return;
    }
    const base::net::SocketAddress bind_addr("0.0.0.0", preferred_data_port);
    base::net::AsyncUDPSocket* udp =
        base::net::AsyncUDPSocket::Create(raw_sock, bind_addr);
    if (udp == nullptr) {
      bind_status = UNKNOWN_ERROR;
      return;
    }
    bound_port = udp->GetLocalAddress().port();
    udp->SignalReadPacket.connect(this, &AirPlayAudioReceiver::OnDataPacket);
    data_socket_.reset(udp);
  });

  if (bind_status != OK) {
    control_->Stop();
    control_.reset();
    return bind_status;
  }

  data_port_ = bound_port;
  running_.store(true, std::memory_order_release);
  AVE_LOG(LS_INFO) << "AirPlayAudioReceiver started: data_port=" << data_port_
                   << " control_port=" << control_->local_port()
                   << " ct=" << static_cast<int>(config_.compression_type);
  return OK;
}

void AirPlayAudioReceiver::Stop() {
  alive_->store(false, std::memory_order_release);
  const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
  if (!was_running && data_socket_ == nullptr && control_ == nullptr) {
    return;
  }

  if (io_thread_ != nullptr) {
    io_thread_->Invoke([this]() {
      if (data_socket_) {
        data_socket_->SignalReadPacket.disconnect(this);
        data_socket_->Close();
        data_socket_.reset();
      }
    });
  }
  if (control_) {
    control_->Stop();
    control_.reset();
  }
  data_port_ = 0;
}

void AirPlayAudioReceiver::Flush(int32_t flush_seq) {
  auto alive = alive_;
  rx_runner_->PostTask([this, alive, flush_seq]() {
    if (!alive->load(std::memory_order_acquire)) {
      return;
    }
    if (flush_seq < 0) {
      ClearRingBuffer();
      seq_initialized_ = false;
      return;
    }
    const auto target_seq = static_cast<uint16_t>(flush_seq & 0xFFFF);
    for (auto& entry : ring_) {
      if (entry.occupied && SeqDiff(entry.seq, target_seq) < 0) {
        entry.occupied = false;
        entry.payload.clear();
      }
    }
    if (seq_initialized_ && SeqDiff(next_expected_seq_, target_seq) < 0) {
      next_expected_seq_ = target_seq;
    }
  });
}

void AirPlayAudioReceiver::FeedDataPacketForTesting(const uint8_t* data,
                                                    size_t size) {
  ProcessRtpPacket(data, size, /*is_resent=*/false);
}

void AirPlayAudioReceiver::OnDataPacket(
    base::net::AsyncPacketSocket* socket,
    const uint8_t* data,
    size_t size,
    const base::net::SocketAddress& /*remote_addr*/,
    int64_t /*packet_time_us*/) {
  if (socket != data_socket_.get() || data == nullptr ||
      size < kRtpHeaderSize) {
    return;
  }
  if (!alive_->load(std::memory_order_acquire)) {
    return;
  }

  std::vector<uint8_t> pkt(data, data + size);
  auto alive = alive_;
  rx_runner_->PostTask([this, alive, bytes = std::move(pkt)]() {
    if (!alive->load(std::memory_order_acquire)) {
      return;
    }
    ProcessRtpPacket(bytes.data(), bytes.size(), /*is_resent=*/false);
  });
}

void AirPlayAudioReceiver::ProcessRtpPacket(const uint8_t* data,
                                            size_t size,
                                            bool is_resent) {
  if (data == nullptr || size <= kRtpHeaderSize) {
    return;
  }

  const uint16_t seq = ReadBe16(data + 2);
  const uint32_t rtp_ts = ReadBe32(data + 4);
  const uint8_t* enc_payload = data + kRtpHeaderSize;
  const size_t payload_len = size - kRtpHeaderSize;

  // Ignore AAC-ELD 4-byte "no data" marker packets (16 bytes total).
  if (config_.compression_type == 8 && payload_len == 4 &&
      std::memcmp(enc_payload, kAacEldNoDataMarker.data(), 4) == 0) {
    return;
  }

  // Ignore initial 44-byte ALAC format-info packets (32-byte payload).
  if (config_.compression_type == 2 && size == 44) {
    return;
  }

  if (!format_notified_) {
    format_notified_ = true;
    if (callbacks_.on_format_changed) {
      callbacks_.on_format_changed(BuildAudioFormat());
    }
  }

  if (!seq_initialized_) {
    seq_initialized_ = true;
    next_expected_seq_ = seq;
    highest_received_seq_ = seq;
  } else {
    const int16_t diff_from_next = SeqDiff(seq, next_expected_seq_);
    if (diff_from_next < 0) {
      // Duplicate or already-emitted packet (common with AAC-ELD 3x
      // redundancy).
      return;
    }
    if (diff_from_next >= static_cast<int16_t>(kMaxGapBeforeReset)) {
      // Large sequence discontinuity: reset ring buffer to current seq.
      ClearRingBuffer();
      next_expected_seq_ = seq;
      highest_received_seq_ = seq;
    } else if (!is_resent && SeqDiff(seq, highest_received_seq_) > 1) {
      const auto gap_start = static_cast<uint16_t>(highest_received_seq_ + 1);
      const auto gap_count = static_cast<uint16_t>(
          static_cast<uint16_t>(seq - highest_received_seq_) - 1);
      if (control_ && gap_count > 0 && gap_count <= 16) {
        control_->RequestRetransmit(gap_start, gap_count);
      }
    }
    if (SeqDiff(seq, highest_received_seq_) > 0) {
      highest_received_seq_ = seq;
    }
  }

  RingEntry& slot = ring_[seq % kRingBufferSize];
  if (slot.occupied && slot.seq == seq) {
    // Already buffered duplicate.
    return;
  }

  std::vector<uint8_t> plain(payload_len);
  if (config_.encrypted) {
    if (decryptor_.DecryptPacket(enc_payload, plain.data(), payload_len) !=
        OK) {
      AVE_LOG(LS_WARNING) << "AirPlayAudioReceiver: AES-CBC decrypt failed";
      return;
    }
  } else {
    std::memcpy(plain.data(), enc_payload, payload_len);
  }

  slot.occupied = true;
  slot.seq = seq;
  slot.rtp_timestamp = rtp_ts;
  slot.payload = std::move(plain);

  DrainReadyPackets();
}

void AirPlayAudioReceiver::DrainReadyPackets() {
  // Advance past missing packets if the buffer has grown beyond kMaxGapToWait.
  while (seq_initialized_) {
    const int16_t buffered_span =
        SeqDiff(highest_received_seq_, next_expected_seq_);
    RingEntry& slot = ring_[next_expected_seq_ % kRingBufferSize];
    if (!slot.occupied || slot.seq != next_expected_seq_) {
      if (buffered_span > static_cast<int16_t>(kMaxGapToWait)) {
        next_expected_seq_ = static_cast<uint16_t>(next_expected_seq_ + 1);
        continue;
      }
      break;
    }

    AirPlayAudioFrame frame;
    frame.codec_id = (config_.compression_type == 2)
                         ? media::CodecId::AVE_CODEC_ID_ALAC
                         : media::CodecId::AVE_CODEC_ID_AAC;
    frame.data = std::move(slot.payload);
    frame.rtp_timestamp = slot.rtp_timestamp;
    frame.pts_us = ComputePtsUs(slot.rtp_timestamp);
    frame.seq_num = slot.seq;

    slot.occupied = false;
    slot.payload.clear();
    next_expected_seq_ = static_cast<uint16_t>(next_expected_seq_ + 1);

    if (callbacks_.on_audio_frame) {
      callbacks_.on_audio_frame(std::move(frame));
    }
  }
}

int64_t AirPlayAudioReceiver::ComputePtsUs(uint32_t rtp_timestamp) {
  const uint32_t sample_rate =
      (config_.sample_rate > 0) ? config_.sample_rate : 44100;
  if (have_sync_) {
    const auto delta_samples =
        static_cast<int32_t>(rtp_timestamp - sync_rtp_ts_);
    const int64_t delta_us =
        (static_cast<int64_t>(delta_samples) * 1000000LL) / sample_rate;
    return sync_local_us_ + delta_us;
  }
  if (!have_base_rtp_) {
    have_base_rtp_ = true;
    base_rtp_ts_ = rtp_timestamp;
  }
  const auto delta_samples = static_cast<int32_t>(rtp_timestamp - base_rtp_ts_);
  return (static_cast<int64_t>(delta_samples) * 1000000LL) / sample_rate;
}

AirPlayAudioFormat AirPlayAudioReceiver::BuildAudioFormat() const {
  AirPlayAudioFormat fmt;
  fmt.sample_rate = config_.sample_rate > 0 ? config_.sample_rate : 44100;
  fmt.channels = config_.channels > 0 ? config_.channels : 2;
  if (config_.compression_type == 2) {
    fmt.codec_id = media::CodecId::AVE_CODEC_ID_ALAC;
    fmt.samples_per_frame =
        config_.samples_per_frame > 0 ? config_.samples_per_frame : 352;
    fmt.extradata = BuildAlacMagicCookie(fmt.samples_per_frame, fmt.sample_rate,
                                         static_cast<uint8_t>(fmt.channels));
  } else if (config_.compression_type == 4) {
    fmt.codec_id = media::CodecId::AVE_CODEC_ID_AAC;
    fmt.samples_per_frame =
        config_.samples_per_frame > 0 ? config_.samples_per_frame : 1024;
    // AAC-LC 44100Hz stereo AudioSpecificConfig
    fmt.extradata = {0x12, 0x10};
  } else {
    // Default: AAC-ELD (ct == 8)
    fmt.codec_id = media::CodecId::AVE_CODEC_ID_AAC;
    fmt.samples_per_frame =
        config_.samples_per_frame > 0 ? config_.samples_per_frame : 480;
    // AAC-ELD 44100Hz stereo 480-sample AudioSpecificConfig (UxPlay/Apple)
    fmt.extradata = {0xF8, 0xE8, 0x50, 0x00};
  }
  return fmt;
}

void AirPlayAudioReceiver::ClearRingBuffer() {
  for (auto& entry : ring_) {
    entry.occupied = false;
    entry.payload.clear();
  }
}

}  // namespace airplay
}  // namespace cast
}  // namespace ave
