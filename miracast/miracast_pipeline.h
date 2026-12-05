/*
 * miracast_pipeline.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_MIRACAST_MIRACAST_PIPELINE_H_
#define AV_CAST_MIRACAST_MIRACAST_PIPELINE_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "base/errors.h"
#include "base/third_party/sigslot/sigslot.h"
#include "media/foundation/media_frame.h"
#include "media/foundation/media_meta.h"

namespace ave {
namespace base {
class TaskRunner;
class TaskRunnerFactory;
namespace net {
class AsyncPacketSocket;
class AsyncUDPSocket;
class SocketAddress;
class SocketThread;
}  // namespace net
}  // namespace base

namespace media {
class AudioDevice;
class CodecFactory;
class VideoRender;
namespace mpeg2ts {
class TSParser;
}  // namespace mpeg2ts
}  // namespace media

namespace cast {
namespace miracast {

struct MiracastMediaStats {
  uint16_t local_rtp_port = 0;
  uint64_t rtp_packets_received = 0;
  uint64_t rtp_packets_lost = 0;
  uint64_t ts_packets_parsed = 0;
  uint64_t video_frames_demuxed = 0;
  uint64_t video_frames_decoded = 0;
  uint64_t video_frames_rendered = 0;
  uint64_t audio_frames_demuxed = 0;
  uint64_t audio_frames_decoded = 0;
  uint64_t audio_frames_played = 0;
  uint64_t bytes_received = 0;
  int video_width = 0;
  int video_height = 0;
  std::string video_mime;
  std::string audio_mime;
};

struct MiracastPipelineConfig {
  // Local UDP port to bind for RTP reception. 0 lets the OS assign an
  // ephemeral port.
  uint16_t rtp_port = 19000;
  // UDP SO_RCVBUF size in bytes (helps absorb 1080p60 bursts).
  int udp_recv_buffer_bytes = 2 * 1024 * 1024;
  // Optional shared network Reactor thread used strictly for non-blocking UDP
  // socket I/O. When null, MiracastPipeline creates and owns a SocketThread.
  base::net::SocketThread* io_thread = nullptr;

  // Optional TaskRunnerFactory used to create demux/decode/playback
  // TaskRunners. When null, the default factory is used.
  base::TaskRunnerFactory* task_runner_factory = nullptr;

  // Optional injected media decoding & playback components (all from media/).
  // When codec_factory is null, the pipeline operates in demux-only mode.
  std::shared_ptr<media::CodecFactory> codec_factory;
  std::shared_ptr<media::VideoRender> video_render;
  std::shared_ptr<media::AudioDevice> audio_device;

  // When true, decoded video frames render immediately and decoded audio plays
  // directly without A/V sync pacing. Future shared media::AvSyncController
  // integration will hook in when freerun is false.
  bool freerun = true;
};

// Media data plane for Miracast Sink:
//   UDP RTP (PT=33 MP2T) -> RTP depacketizer + seq loss detector
//                        -> media::mpeg2ts::TSParser
//                        -> demuxed Video/Audio MediaFrame delivery
class MiracastPipeline : public sigslot::has_slots<> {
 public:
  class Listener {
   public:
    virtual ~Listener() = default;

    // Called when RTP sequence-number gap indicates packet loss (used by
    // MiracastSink to trigger M13 wfd_idr_request).
    virtual void OnPacketLoss(uint32_t /*lost_packets*/) {}

    // Called when raw 188-byte MPEG-2 TS packets are extracted (e.g. for dump).
    virtual void OnTsPacket(const uint8_t* /*ts_packet*/, size_t /*size*/) {}

    virtual void OnVideoFormatChanged(
        const std::shared_ptr<media::MediaMeta>& /*format*/) {}
    virtual void OnAudioFormatChanged(
        const std::shared_ptr<media::MediaMeta>& /*format*/) {}

    virtual void OnVideoFrame(
        const std::shared_ptr<media::MediaFrame>& /*frame*/) {}
    virtual void OnAudioFrame(
        const std::shared_ptr<media::MediaFrame>& /*frame*/) {}

    virtual void OnPipelineError(status_t /*error*/) {}
  };

  explicit MiracastPipeline(MiracastPipelineConfig config = {});
  ~MiracastPipeline() override;

  MiracastPipeline(const MiracastPipeline&) = delete;
  MiracastPipeline& operator=(const MiracastPipeline&) = delete;

  // Registers or clears the listener synchronously on demux_runner_.
  void SetListener(Listener* listener);

  // Updates the video render sink (e.g. Android Surface lifecycle changes).
  void SetVideoRender(std::shared_ptr<media::VideoRender> video_render);

  // Toggles freerun playback mode (true = render immediately without A/V sync).
  void SetFreerun(bool freerun);
  bool freerun() const;

  // Binds the UDP RTP socket and prepares the MPEG-2 TS demuxer.
  // Returns OK once the socket is bound; local_rtp_port() then holds the
  // concrete bound port.
  status_t Start();

  // Synchronously stops UDP reception and resets the TS demuxer.
  // Guaranteed no listener callbacks execute after Stop() returns.
  void Stop();

  bool IsRunning() const;
  uint16_t local_rtp_port() const;
  MiracastMediaStats GetStats() const;

  // Injects a single RTP/UDP (or raw TS) datagram directly into the pipeline
  // (primarily for unit testing and offline replay).
  status_t FeedRtpPacket(const uint8_t* data, size_t size);

 private:
  class VideoDecoderPlayer;
  class AudioDecoderPlayer;

  void OnUdpRead(base::net::AsyncPacketSocket* socket,
                 const uint8_t* data,
                 size_t size,
                 const base::net::SocketAddress& remote_addr,
                 int64_t timestamp_us);
  void OnUdpClose(base::net::AsyncPacketSocket* socket, int32_t error);

  void EnsurePlayersCreatedOnThread();
  void StopPlayersOnThread();
  status_t ProcessDatagramOnThread(const uint8_t* data, size_t size);
  void FeedTsPayloadOnThread(const uint8_t* payload, size_t size);
  void DrainDemuxedFramesOnThread();
  void RunOnIoThreadSync(std::function<void()> task);
  void RunOnDemuxRunnerSync(std::function<void()> task);

  MiracastPipelineConfig config_;
  std::unique_ptr<base::net::SocketThread> owned_io_thread_;
  base::net::SocketThread* io_thread_ = nullptr;
  std::unique_ptr<base::TaskRunnerFactory> owned_task_runner_factory_;
  base::TaskRunnerFactory* task_runner_factory_ = nullptr;
  std::unique_ptr<base::TaskRunner> demux_runner_;
  std::shared_ptr<std::atomic<bool>> alive_;

  mutable std::mutex stats_mutex_;
  MiracastMediaStats stats_;
  bool running_ = false;

  // io_thread_-only state.
  std::unique_ptr<base::net::AsyncUDPSocket> udp_socket_;

  // demux_runner_-only state.
  Listener* listener_ = nullptr;
  std::unique_ptr<media::mpeg2ts::TSParser> ts_parser_;
  std::unique_ptr<VideoDecoderPlayer> video_player_;
  std::unique_ptr<AudioDecoderPlayer> audio_player_;
  bool has_last_seq_ = false;
  uint16_t last_seq_ = 0;
  bool video_format_reported_ = false;
  bool audio_format_reported_ = false;
};

}  // namespace miracast
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_MIRACAST_MIRACAST_PIPELINE_H_
