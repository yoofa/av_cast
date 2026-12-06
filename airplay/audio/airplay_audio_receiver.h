/*
 * airplay_audio_receiver.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_AIRPLAY_AUDIO_AIRPLAY_AUDIO_RECEIVER_H_
#define AV_CAST_AIRPLAY_AUDIO_AIRPLAY_AUDIO_RECEIVER_H_

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "av_cast/airplay/audio/raop_control.h"
#include "av_cast/airplay/auth/airplay_crypto.h"
#include "av_cast/airplay/timing/airplay_timing.h"
#include "base/errors.h"
#include "base/net/async_udp_socket.h"
#include "base/net/socket_address.h"
#include "base/net/socket_thread.h"
#include "base/task_util/task_runner.h"
#include "base/third_party/sigslot/sigslot.h"
#include "media/codec/codec_id.h"

namespace ave {
namespace cast {
namespace airplay {

struct AirPlayAudioConfig {
  // AirPlay compression type: 2 = ALAC, 4 = AAC-LC, 8 = AAC-ELD.
  uint8_t compression_type = 8;
  uint32_t sample_rate = 44100;
  uint32_t channels = 2;
  uint32_t samples_per_frame = 480;
  Aes128Key aes_key{};
  Aes128Key aes_iv{};
  bool encrypted = true;
};

struct AirPlayAudioFormat {
  media::CodecId codec_id = media::CodecId::AVE_CODEC_ID_AAC;
  uint32_t sample_rate = 44100;
  uint32_t channels = 2;
  uint32_t samples_per_frame = 480;
  std::vector<uint8_t> extradata;
};

struct AirPlayAudioFrame {
  media::CodecId codec_id = media::CodecId::AVE_CODEC_ID_AAC;
  std::vector<uint8_t> data;
  uint32_t rtp_timestamp = 0;
  int64_t pts_us = 0;
  uint16_t seq_num = 0;
};

// Receives RAOP UDP audio data packets on the shared SocketThread (io_thread),
// then decrypts (AES-128-CBC), deduplicates/reorders via a ring buffer,
// requests retransmits through RaopControl, and emits ordered audio frames on
// its dedicated TaskRunner.
class AirPlayAudioReceiver : public sigslot::has_slots<> {
 public:
  struct Callbacks {
    std::function<void(const AirPlayAudioFormat&)> on_format_changed;
    std::function<void(AirPlayAudioFrame)> on_audio_frame;
  };

  AirPlayAudioReceiver(base::net::SocketThread* io_thread,
                       std::unique_ptr<base::TaskRunner> rx_runner,
                       const AirPlayAudioConfig& config,
                       const AirPlayTiming* timing,
                       Callbacks callbacks);
  ~AirPlayAudioReceiver() override;

  AirPlayAudioReceiver(const AirPlayAudioReceiver&) = delete;
  AirPlayAudioReceiver& operator=(const AirPlayAudioReceiver&) = delete;

  status_t Start(const base::net::SocketAddress& remote_control_addr,
                 uint16_t preferred_data_port = 0,
                 uint16_t preferred_control_port = 0);
  void Stop();

  // Flushes buffered audio frames (optionally up to |flush_seq| if >= 0).
  void Flush(int32_t flush_seq = -1);

  uint16_t data_port() const { return data_port_; }
  uint16_t control_port() const {
    return control_ ? control_->local_port() : 0;
  }

  // Feeds an incoming RTP audio packet directly (for unit tests).
  void FeedDataPacketForTesting(const uint8_t* data, size_t size);

 private:
  static constexpr size_t kRingBufferSize = 256;
  static constexpr uint16_t kMaxGapBeforeReset = 128;
  static constexpr uint16_t kMaxGapToWait = 8;

  struct RingEntry {
    bool occupied = false;
    uint16_t seq = 0;
    uint32_t rtp_timestamp = 0;
    std::vector<uint8_t> payload;
  };

  void OnDataPacket(base::net::AsyncPacketSocket* socket,
                    const uint8_t* data,
                    size_t size,
                    const base::net::SocketAddress& remote_addr,
                    int64_t packet_time_us);
  void ProcessRtpPacket(const uint8_t* data, size_t size, bool is_resent);
  void DrainReadyPackets();
  int64_t ComputePtsUs(uint32_t rtp_timestamp);
  AirPlayAudioFormat BuildAudioFormat() const;
  void ClearRingBuffer();

  base::net::SocketThread* io_thread_;
  AirPlayAudioConfig config_;
  const AirPlayTiming* timing_;
  Callbacks callbacks_;

  Aes128CbcDecryptor decryptor_;
  std::unique_ptr<base::net::AsyncUDPSocket> data_socket_;
  std::unique_ptr<RaopControl> control_;
  uint16_t data_port_ = 0;

  // Accessed exclusively on rx_runner_.
  std::array<RingEntry, kRingBufferSize> ring_{};
  bool format_notified_ = false;
  bool seq_initialized_ = false;
  uint16_t next_expected_seq_ = 0;
  uint16_t highest_received_seq_ = 0;
  bool have_sync_ = false;
  uint32_t sync_rtp_ts_ = 0;
  int64_t sync_local_us_ = 0;
  bool have_base_rtp_ = false;
  uint32_t base_rtp_ts_ = 0;

  std::atomic<bool> running_{false};
  std::shared_ptr<std::atomic<bool>> alive_;

  // Declared last so pending tasks finish before member teardown.
  std::unique_ptr<base::TaskRunner> rx_runner_;
};

}  // namespace airplay
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_AIRPLAY_AUDIO_AIRPLAY_AUDIO_RECEIVER_H_
