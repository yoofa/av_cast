/*
 * airplay_pipeline.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_AIRPLAY_AIRPLAY_PIPELINE_H_
#define AV_CAST_AIRPLAY_AIRPLAY_PIPELINE_H_

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include "av_cast/airplay/airplay_config.h"
#include "av_cast/airplay/audio/airplay_audio_receiver.h"
#include "av_cast/airplay/video/mirror_packet.h"
#include "base/errors.h"
#include "media/foundation/media_frame.h"
#include "media/foundation/media_meta.h"

namespace ave {
namespace base {
class TaskRunnerFactory;
}  // namespace base

namespace media {
class AudioDevice;
class CodecFactory;
class VideoRender;
}  // namespace media

namespace cast {
namespace airplay {

struct AirPlayPipelineConfig {
  base::TaskRunnerFactory* task_runner_factory = nullptr;
  std::shared_ptr<media::CodecFactory> codec_factory;
  std::shared_ptr<media::VideoRender> video_render;
  std::shared_ptr<media::AudioDevice> audio_device;
  bool freerun = true;
};

// Media decode & playback pipeline for AirPlay Screen Mirroring.
// Consumes decrypted Annex-B H.264/H.265 video frames and decrypted RAOP
// AAC-ELD/AAC-LC/ALAC audio frames, decodes them via media::CodecFactory,
// renders video via media::VideoRender (with late-surface GOP caching), and
// plays audio via media::AudioDevice/AudioTrack.
class AirPlayPipeline {
 public:
  class Listener {
   public:
    virtual ~Listener() = default;

    virtual void OnVideoFormatChanged(
        const std::shared_ptr<media::MediaMeta>& /*format*/) {}
    virtual void OnAudioFormatChanged(
        const std::shared_ptr<media::MediaMeta>& /*format*/) {}
    virtual void OnVideoFrame(
        const std::shared_ptr<media::MediaFrame>& /*frame*/) {}
    virtual void OnAudioFrame(
        const std::shared_ptr<media::MediaFrame>& /*frame*/) {}
  };

  explicit AirPlayPipeline(AirPlayPipelineConfig config = {});
  ~AirPlayPipeline();

  AirPlayPipeline(const AirPlayPipeline&) = delete;
  AirPlayPipeline& operator=(const AirPlayPipeline&) = delete;

  void SetListener(Listener* listener);
  void SetVideoRender(std::shared_ptr<media::VideoRender> video_render);
  void SetFreerun(bool freerun);
  bool freerun() const;

  // Sets audio playback volume in AirPlay dB (-144.0 = mute, 0.0 = full).
  void SetVolumeDb(float volume_db);
  float volume_db() const { return volume_db_.load(std::memory_order_acquire); }

  status_t Start();
  void Stop();
  bool IsRunning() const;

  // Video input from AirPlayVideoReceiver.
  void OnVideoCodecConfig(const MirrorCodecConfig& config);
  void OnVideoFrame(const MirrorVideoFrame& frame, int64_t pts_us);
  void OnVideoPaused();
  static void OnVideoResumed();

  // Audio input from AirPlayAudioReceiver.
  void OnAudioFormatChanged(const AirPlayAudioFormat& format);
  void OnAudioFrame(const AirPlayAudioFrame& frame);
  void FlushAudio();

  AirPlayMediaStats GetStats() const;

 private:
  class VideoDecoderPlayer;
  class AudioDecoderPlayer;

  AirPlayPipelineConfig config_;
  std::unique_ptr<base::TaskRunnerFactory> owned_task_runner_factory_;
  base::TaskRunnerFactory* task_runner_factory_ = nullptr;

  mutable std::mutex mutex_;
  Listener* listener_ = nullptr;
  bool running_ = false;
  AirPlayMediaStats stats_;

  std::unique_ptr<VideoDecoderPlayer> video_player_;
  std::unique_ptr<AudioDecoderPlayer> audio_player_;
  std::atomic<float> volume_db_{0.0f};
  std::atomic<float> volume_gain_{1.0f};
};

}  // namespace airplay
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_AIRPLAY_AIRPLAY_PIPELINE_H_
