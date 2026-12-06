/*
 * airplay_pipeline.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/airplay/airplay_pipeline.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <functional>
#include <thread>
#include <utility>
#include <vector>

#include "base/logging.h"
#include "base/task_util/default_task_runner_factory.h"
#include "base/task_util/task_runner.h"
#include "media/audio/audio.h"
#include "media/audio/audio_device.h"
#include "media/audio/audio_format.h"
#include "media/audio/audio_track.h"
#include "media/audio/channel_layout.h"
#include "media/codec/codec.h"
#include "media/codec/codec_buffer.h"
#include "media/codec/codec_factory.h"
#include "media/codec/codec_id.h"
#include "media/foundation/media_mimes.h"
#include "media/video/video_render.h"

namespace ave {
namespace cast {
namespace airplay {

namespace {

constexpr size_t kMaxPendingVideoFrames = 32;
constexpr size_t kMaxCachedGopFrames = 24;
constexpr size_t kMaxPendingAudioFrames = 32;
constexpr int kMaxQueuedAudioChunks = 24;
constexpr int kAudioWriteZeroRetries = 25;
constexpr uint32_t kDefaultAirPlayAudioSampleRate = 44100;

std::unique_ptr<base::TaskRunner> CreateWorkerRunner(
    base::TaskRunnerFactory* factory,
    const char* name) {
  if (factory != nullptr) {
    return std::make_unique<base::TaskRunner>(factory->CreateTaskRunner(
        name, base::TaskRunnerFactory::Priority::HIGH));
  }
  auto default_factory = base::CreateDefaultTaskRunnerFactory();
  return std::make_unique<base::TaskRunner>(default_factory->CreateTaskRunner(
      name, base::TaskRunnerFactory::Priority::HIGH));
}

bool SamePrivateData(const std::shared_ptr<media::MediaMeta>& a,
                     const std::shared_ptr<media::MediaMeta>& b) {
  auto pa = a ? a->private_data() : nullptr;
  auto pb = b ? b->private_data() : nullptr;
  const size_t sa = pa ? pa->size() : 0;
  const size_t sb = pb ? pb->size() : 0;
  if (sa != sb) {
    return false;
  }
  if (sa == 0) {
    return true;
  }
  return std::memcmp(pa->data(), pb->data(), sa) == 0;
}

void ConvertToPcm16LeWithGain(const uint8_t* src,
                              size_t src_size,
                              media::CodecId codec_id,
                              float gain,
                              std::vector<uint8_t>* out) {
  out->clear();
  if (src == nullptr || src_size == 0) {
    return;
  }

  if (codec_id == media::CodecId::AVE_CODEC_ID_PCM_F32LE) {
    const size_t sample_count = src_size / sizeof(float);
    out->resize(sample_count * sizeof(int16_t));
    auto* dst = reinterpret_cast<int16_t*>(out->data());
    for (size_t i = 0; i < sample_count; ++i) {
      float sample = 0.0f;
      std::memcpy(&sample, src + i * sizeof(float), sizeof(float));
      const float clamped = std::clamp(sample * gain, -1.0f, 1.0f);
      dst[i] = static_cast<int16_t>(std::lrintf(clamped * 32767.0f));
    }
    return;
  }

  if (codec_id == media::CodecId::AVE_CODEC_ID_PCM_S32LE) {
    const size_t sample_count = src_size / sizeof(int32_t);
    out->resize(sample_count * sizeof(int16_t));
    auto* dst = reinterpret_cast<int16_t*>(out->data());
    for (size_t i = 0; i < sample_count; ++i) {
      int32_t sample = 0;
      std::memcpy(&sample, src + i * sizeof(int32_t), sizeof(int32_t));
      const float scaled = std::clamp(static_cast<float>(sample >> 16) * gain,
                                      -32768.0f, 32767.0f);
      dst[i] = static_cast<int16_t>(std::lrintf(scaled));
    }
    return;
  }

  if (codec_id == media::CodecId::AVE_CODEC_ID_PCM_S16BE) {
    const size_t sample_count = src_size / 2;
    out->resize(sample_count * 2);
    auto* dst = reinterpret_cast<int16_t*>(out->data());
    for (size_t i = 0; i < sample_count; ++i) {
      const auto raw =
          static_cast<int16_t>((static_cast<uint16_t>(src[i * 2]) << 8U) |
                               static_cast<uint16_t>(src[i * 2 + 1]));
      const float scaled =
          std::clamp(static_cast<float>(raw) * gain, -32768.0f, 32767.0f);
      dst[i] = static_cast<int16_t>(std::lrintf(scaled));
    }
    return;
  }

  // Default: interleaved S16LE PCM.
  if (std::fabs(gain - 1.0f) < 0.001f) {
    out->assign(src, src + src_size);
    return;
  }
  const size_t sample_count = src_size / sizeof(int16_t);
  out->resize(sample_count * sizeof(int16_t));
  auto* dst = reinterpret_cast<int16_t*>(out->data());
  for (size_t i = 0; i < sample_count; ++i) {
    int16_t sample = 0;
    std::memcpy(&sample, src + i * sizeof(int16_t), sizeof(int16_t));
    const float scaled =
        std::clamp(static_cast<float>(sample) * gain, -32768.0f, 32767.0f);
    dst[i] = static_cast<int16_t>(std::lrintf(scaled));
  }
}

bool IsVideoKeyFrame(const uint8_t* data,
                     size_t size,
                     media::CodecId codec_id) {
  if (data == nullptr || size < 4) {
    return false;
  }
  size_t i = 0;
  while (i + 3 < size) {
    size_t nal_start = 0;
    if (data[i] == 0x00 && data[i + 1] == 0x00 && data[i + 2] == 0x01) {
      nal_start = i + 3;
    } else if (i + 4 < size && data[i] == 0x00 && data[i + 1] == 0x00 &&
               data[i + 2] == 0x00 && data[i + 3] == 0x01) {
      nal_start = i + 4;
    }
    if (nal_start > 0 && nal_start < size) {
      const uint8_t header = data[nal_start];
      if (codec_id == media::CodecId::AVE_CODEC_ID_H264) {
        if ((header & 0x1FU) == 5) {
          return true;
        }
      } else if (codec_id == media::CodecId::AVE_CODEC_ID_HEVC) {
        const uint8_t nal_type = (header >> 1U) & 0x3FU;
        if (nal_type >= 16 && nal_type <= 21) {
          return true;
        }
      }
      i = nal_start;
      continue;
    }
    ++i;
  }
  return false;
}

}  // namespace

// =============================================================================
// VideoDecoderPlayer
// =============================================================================
class AirPlayPipeline::VideoDecoderPlayer final : public media::CodecCallback {
 public:
  VideoDecoderPlayer(base::TaskRunnerFactory* task_runner_factory,
                     std::shared_ptr<media::CodecFactory> codec_factory,
                     std::shared_ptr<media::VideoRender> video_render,
                     bool freerun,
                     std::function<void()> on_decoded,
                     std::function<void()> on_rendered)
      : codec_factory_(std::move(codec_factory)),
        video_render_(std::move(video_render)),
        freerun_(freerun),
        on_decoded_(std::move(on_decoded)),
        on_rendered_(std::move(on_rendered)),
        runner_(CreateWorkerRunner(task_runner_factory, "airplay_vdec")) {}

  ~VideoDecoderPlayer() override { Stop(); }

  void SetVideoRender(std::shared_ptr<media::VideoRender> video_render) {
    if (stopping_.load()) {
      return;
    }
    runner_->PostTaskAndWait(
        [this, render = std::move(video_render)]() mutable {
          if (video_render_ == render) {
            return;
          }
          video_render_ = std::move(render);
          if (codec_) {
            TeardownCodecOnRunner();
          }
          pending_frames_.clear();
          if (!video_render_) {
            gop_cache_.clear();
            return;
          }
          if (!gop_cache_.empty() && current_format_) {
            if (ConfigureCodecOnRunner()) {
              while (!gop_cache_.empty()) {
                pending_frames_.push_back(std::move(gop_cache_.front()));
                gop_cache_.pop_front();
              }
              DrainInputsOnRunner();
            } else {
              gop_cache_.clear();
            }
          }
        });
  }

  void SetFreerun(bool freerun) { freerun_.store(freerun); }
  bool freerun() const { return freerun_.load(); }

  void OnFormatChanged(const std::shared_ptr<media::MediaMeta>& format) {
    if (stopping_.load() || !format) {
      return;
    }
    runner_->PostTask([this, format]() {
      if (stopping_.load()) {
        return;
      }
      const bool changed = !current_format_ ||
                           current_format_->mime() != format->mime() ||
                           current_format_->codec() != format->codec() ||
                           (format->width() > 0 &&
                            current_format_->width() != format->width()) ||
                           (format->height() > 0 &&
                            current_format_->height() != format->height()) ||
                           !SamePrivateData(current_format_, format);
      current_format_ = format;
      if (changed) {
        gop_cache_.clear();
        if (codec_) {
          AVE_LOG(LS_INFO) << "AirPlayPipeline: video format changed ("
                           << format->width() << "x" << format->height()
                           << "), reconfiguring decoder";
          TeardownCodecOnRunner();
        }
      }
    });
  }

  void OnDiscontinuity() {
    if (stopping_.load()) {
      return;
    }
    runner_->PostTask([this]() {
      if (stopping_.load()) {
        return;
      }
      pending_frames_.clear();
      gop_cache_.clear();
      if (codec_) {
        codec_->Flush();
      }
    });
  }

  void OnFrame(const std::shared_ptr<media::MediaFrame>& frame) {
    if (stopping_.load() || !frame || frame->size() == 0) {
      return;
    }
    runner_->PostTask([this, frame]() {
      if (stopping_.load()) {
        return;
      }
      if (!video_render_) {
        CacheFrameWithoutRenderOnRunner(frame);
        return;
      }
      if (!codec_) {
        if (!ConfigureCodecOnRunner()) {
          return;
        }
      }
      if (pending_frames_.size() >= kMaxPendingVideoFrames) {
        pending_frames_.pop_front();
      }
      pending_frames_.push_back(frame);
      DrainInputsOnRunner();
    });
  }

  void Stop() {
    if (stopping_.exchange(true)) {
      return;
    }
    if (runner_) {
      runner_->PostTaskAndWait([this]() {
        TeardownCodecOnRunner();
        pending_frames_.clear();
        gop_cache_.clear();
      });
      runner_->PostTaskAndWait([]() {});
      runner_.reset();
    }
  }

  // media::CodecCallback
  void OnInputBufferAvailable(size_t index) override {
    if (stopping_.load() || !runner_) {
      return;
    }
    runner_->PostTask([this, index]() {
      if (stopping_.load() || !codec_) {
        return;
      }
      free_input_indices_.push_back(index);
      DrainInputsOnRunner();
    });
  }

  void OnOutputBufferAvailable(size_t index) override {
    if (stopping_.load() || !runner_) {
      return;
    }
    runner_->PostTask([this, index]() {
      if (stopping_.load() || !codec_) {
        return;
      }
      HandleOutputBufferOnRunner(index);
    });
  }

  void OnOutputFormatChanged(
      const std::shared_ptr<media::MediaMeta>& format) override {
    if (!format) {
      return;
    }
    AVE_LOG(LS_INFO) << "AirPlayPipeline: video decoder output "
                     << format->width() << "x" << format->height();
  }

  void OnError(status_t error) override {
    AVE_LOG(LS_ERROR) << "AirPlayPipeline: video decoder error "
                      << StatusToString(error);
  }

  void OnFrameRendered(std::shared_ptr<media::Message> /*notify*/) override {}

 private:
  void CacheFrameWithoutRenderOnRunner(
      const std::shared_ptr<media::MediaFrame>& frame) {
    if (!current_format_) {
      return;
    }
    const media::CodecId codec_id = current_format_->codec();
    if (IsVideoKeyFrame(frame->data(), frame->size(), codec_id)) {
      gop_cache_.clear();
      gop_cache_.push_back(frame);
      return;
    }
    if (gop_cache_.empty()) {
      return;
    }
    if (gop_cache_.size() < kMaxCachedGopFrames) {
      gop_cache_.push_back(frame);
    } else {
      gop_cache_.clear();
    }
  }

  bool ConfigureCodecOnRunner() {
    if (!codec_factory_ || !current_format_) {
      return false;
    }
    const media::CodecId codec_id = current_format_->codec();
    if (codec_id == media::CodecId::AVE_CODEC_ID_NONE) {
      return false;
    }

    auto cfg = std::make_shared<media::CodecConfig>();
    cfg->codec_id = codec_id;
    cfg->info.media_type = media::MediaType::VIDEO;
    cfg->info.mime = current_format_->mime();
    cfg->info.is_encoder = false;
    cfg->format = current_format_;
    cfg->video_render = video_render_;

    auto codec = codec_factory_->CreateCodec(*cfg);
    if (!codec) {
      AVE_LOG(LS_ERROR) << "AirPlayPipeline: failed to create video decoder "
                        << "for mime=" << cfg->info.mime;
      return false;
    }

    codec->SetCallback(this);
    status_t err = codec->Configure(cfg);
    if (err != OK) {
      AVE_LOG(LS_ERROR) << "AirPlayPipeline: video codec Configure failed: "
                        << StatusToString(err);
      codec->SetCallback(nullptr);
      codec->Release();
      return false;
    }

    codec_ = std::move(codec);
    free_input_indices_.clear();

    err = codec_->Start();
    if (err != OK) {
      AVE_LOG(LS_ERROR) << "AirPlayPipeline: video codec Start failed: "
                        << StatusToString(err);
      TeardownCodecOnRunner();
      return false;
    }

    AVE_LOG(LS_INFO) << "AirPlayPipeline: video decoder started mime="
                     << cfg->info.mime << " " << current_format_->width() << "x"
                     << current_format_->height();
    return true;
  }

  void TeardownCodecOnRunner() {
    if (codec_) {
      codec_->SetCallback(nullptr);
      codec_->Stop();
      codec_->Release();
      codec_.reset();
    }
    free_input_indices_.clear();
  }

  void DrainInputsOnRunner() {
    if (!codec_) {
      return;
    }
    while (!free_input_indices_.empty() && !pending_frames_.empty()) {
      const size_t idx = free_input_indices_.front();
      auto frame = pending_frames_.front();

      std::shared_ptr<media::CodecBuffer> buf;
      if (codec_->GetInputBuffer(idx, buf) != OK || !buf) {
        free_input_indices_.pop_front();
        continue;
      }

      const size_t payload_size = frame->size();
      if (buf->capacity() < payload_size) {
        buf->EnsureCapacity(payload_size, false);
      }
      if (buf->capacity() < payload_size) {
        pending_frames_.pop_front();
        continue;
      }

      std::memcpy(buf->base(), frame->data(), payload_size);
      buf->SetRange(0, payload_size);

      auto sample_meta = media::MediaMeta::CreatePtr(
          media::MediaType::VIDEO, media::MediaMeta::FormatType::kSample);
      if (frame->meta()) {
        sample_meta->SetPts(frame->meta()->pts());
        sample_meta->SetDts(frame->meta()->dts());
      }
      buf->format() = std::move(sample_meta);

      free_input_indices_.pop_front();
      pending_frames_.pop_front();

      const status_t err = codec_->QueueInputBuffer(idx);
      if (err != OK) {
        AVE_LOG(LS_WARNING)
            << "AirPlayPipeline: video QueueInputBuffer failed: "
            << StatusToString(err);
      }
    }
  }

  void HandleOutputBufferOnRunner(size_t index) {
    std::shared_ptr<media::CodecBuffer> out_buf;
    if (codec_->GetOutputBuffer(index, out_buf) != OK) {
      codec_->ReleaseOutputBuffer(index, false);
      return;
    }

    if (out_buf && out_buf->format() && out_buf->format()->eos()) {
      codec_->ReleaseOutputBuffer(index, false);
      return;
    }

    if (on_decoded_) {
      on_decoded_();
    }

    const bool should_render = true;
    if (should_render && out_buf && out_buf->size() > 0 && video_render_) {
      auto frame = media::MediaFrame::CreateSharedAsCopy(
          out_buf->data(), out_buf->size(), media::MediaType::VIDEO);
      if (auto fmt = out_buf->format()) {
        frame->meta()->SetWidth(fmt->width());
        frame->meta()->SetHeight(fmt->height());
        frame->meta()->SetStride(fmt->stride());
        frame->meta()->SetPixelFormat(fmt->pixel_format());
        frame->meta()->SetPts(fmt->pts());
        frame->meta()->SetDts(fmt->dts());
        frame->meta()->SetRotation(fmt->rotation());
        frame->meta()->SetColorSpace(fmt->color_space());
      }
      video_render_->OnFrame(frame);
    }

    codec_->ReleaseOutputBuffer(index, should_render);
    if (should_render && on_rendered_) {
      on_rendered_();
    }
  }

  std::shared_ptr<media::CodecFactory> codec_factory_;
  std::shared_ptr<media::VideoRender> video_render_;
  std::atomic<bool> freerun_{true};
  std::atomic<bool> stopping_{false};
  std::function<void()> on_decoded_;
  std::function<void()> on_rendered_;
  std::unique_ptr<base::TaskRunner> runner_;

  std::shared_ptr<media::MediaMeta> current_format_;
  std::shared_ptr<media::Codec> codec_;
  std::deque<size_t> free_input_indices_;
  std::deque<std::shared_ptr<media::MediaFrame>> pending_frames_;
  std::deque<std::shared_ptr<media::MediaFrame>> gop_cache_;
};

// =============================================================================
// AudioDecoderPlayer
// =============================================================================
class AirPlayPipeline::AudioDecoderPlayer final : public media::CodecCallback {
 public:
  AudioDecoderPlayer(base::TaskRunnerFactory* task_runner_factory,
                     std::shared_ptr<media::CodecFactory> codec_factory,
                     std::shared_ptr<media::AudioDevice> audio_device,
                     const std::atomic<float>* volume_gain,
                     bool freerun,
                     std::function<void()> on_decoded,
                     std::function<void()> on_played)
      : codec_factory_(std::move(codec_factory)),
        audio_device_(std::move(audio_device)),
        volume_gain_(volume_gain),
        freerun_(freerun),
        on_decoded_(std::move(on_decoded)),
        on_played_(std::move(on_played)),
        dec_runner_(CreateWorkerRunner(task_runner_factory, "airplay_adec")),
        out_runner_(CreateWorkerRunner(task_runner_factory, "airplay_aout")) {}

  ~AudioDecoderPlayer() override { Stop(); }

  void SetFreerun(bool freerun) { freerun_.store(freerun); }

  void OnFormatChanged(const std::shared_ptr<media::MediaMeta>& format) {
    if (stopping_.load() || !format) {
      return;
    }
    dec_runner_->PostTask([this, format]() {
      if (stopping_.load()) {
        return;
      }
      const bool changed =
          !current_format_ || current_format_->mime() != format->mime() ||
          current_format_->codec() != format->codec() ||
          current_format_->sample_rate() != format->sample_rate() ||
          current_format_->channel_layout() != format->channel_layout() ||
          !SamePrivateData(current_format_, format);
      current_format_ = format;
      if (changed && codec_) {
        TeardownCodecOnDecRunner();
      }
    });
  }

  void OnDiscontinuity() {
    if (stopping_.load()) {
      return;
    }
    dec_runner_->PostTask([this]() {
      if (stopping_.load()) {
        return;
      }
      pending_frames_.clear();
      if (codec_) {
        codec_->Flush();
      }
    });
  }

  void OnFrame(const std::shared_ptr<media::MediaFrame>& frame) {
    if (stopping_.load() || !frame || frame->size() == 0) {
      return;
    }
    dec_runner_->PostTask([this, frame]() {
      if (stopping_.load()) {
        return;
      }
      if (!codec_) {
        if (!ConfigureCodecOnDecRunner()) {
          return;
        }
      }
      if (pending_frames_.size() >= kMaxPendingAudioFrames) {
        pending_frames_.pop_front();
      }
      pending_frames_.push_back(frame);
      DrainInputsOnDecRunner();
    });
  }

  void Stop() {
    if (stopping_.exchange(true)) {
      return;
    }
    if (dec_runner_) {
      dec_runner_->PostTaskAndWait([this]() {
        TeardownCodecOnDecRunner();
        pending_frames_.clear();
      });
      dec_runner_->PostTaskAndWait([]() {});
      dec_runner_.reset();
    }
    if (out_runner_) {
      out_runner_->PostTaskAndWait([this]() { CloseAudioTrackOnOutRunner(); });
      out_runner_->PostTaskAndWait([]() {});
      out_runner_.reset();
    }
  }

  // media::CodecCallback
  void OnInputBufferAvailable(size_t index) override {
    if (stopping_.load() || !dec_runner_) {
      return;
    }
    dec_runner_->PostTask([this, index]() {
      if (stopping_.load() || !codec_) {
        return;
      }
      free_input_indices_.push_back(index);
      DrainInputsOnDecRunner();
    });
  }

  void OnOutputBufferAvailable(size_t index) override {
    if (stopping_.load() || !dec_runner_) {
      return;
    }
    dec_runner_->PostTask([this, index]() {
      if (stopping_.load() || !codec_) {
        return;
      }
      HandleOutputBufferOnDecRunner(index);
    });
  }

  void OnOutputFormatChanged(
      const std::shared_ptr<media::MediaMeta>& format) override {
    if (!format) {
      return;
    }
    AVE_LOG(LS_INFO) << "AirPlayPipeline: audio decoder output "
                     << format->sample_rate() << "Hz ch="
                     << media::ChannelLayoutToChannelCount(
                            format->channel_layout());
  }

  void OnError(status_t error) override {
    AVE_LOG(LS_ERROR) << "AirPlayPipeline: audio decoder error "
                      << StatusToString(error);
  }

  void OnFrameRendered(std::shared_ptr<media::Message> /*notify*/) override {}

 private:
  bool ConfigureCodecOnDecRunner() {
    if (!codec_factory_ || !current_format_) {
      return false;
    }
    const media::CodecId codec_id = current_format_->codec();
    if (codec_id == media::CodecId::AVE_CODEC_ID_NONE) {
      return false;
    }

    auto cfg = std::make_shared<media::CodecConfig>();
    cfg->codec_id = codec_id;
    cfg->info.media_type = media::MediaType::AUDIO;
    cfg->info.mime = current_format_->mime();
    cfg->info.is_encoder = false;
    cfg->format = current_format_;

    auto codec = codec_factory_->CreateCodec(*cfg);
    if (!codec) {
      AVE_LOG(LS_ERROR) << "AirPlayPipeline: failed to create audio decoder "
                        << "for mime=" << cfg->info.mime;
      return false;
    }

    codec->SetCallback(this);
    status_t err = codec->Configure(cfg);
    if (err != OK) {
      AVE_LOG(LS_ERROR) << "AirPlayPipeline: audio codec Configure failed: "
                        << StatusToString(err);
      codec->SetCallback(nullptr);
      codec->Release();
      return false;
    }

    configured_sample_rate_ = current_format_->sample_rate() > 0
                                  ? current_format_->sample_rate()
                                  : kDefaultAirPlayAudioSampleRate;
    configured_channel_layout_ =
        current_format_->channel_layout() != media::CHANNEL_LAYOUT_NONE
            ? current_format_->channel_layout()
            : media::CHANNEL_LAYOUT_STEREO;
    codec_ = std::move(codec);
    free_input_indices_.clear();

    err = codec_->Start();
    if (err != OK) {
      AVE_LOG(LS_ERROR) << "AirPlayPipeline: audio codec Start failed: "
                        << StatusToString(err);
      TeardownCodecOnDecRunner();
      return false;
    }

    AVE_LOG(LS_INFO) << "AirPlayPipeline: audio decoder started mime="
                     << cfg->info.mime << " " << configured_sample_rate_
                     << "Hz ch="
                     << media::ChannelLayoutToChannelCount(
                            configured_channel_layout_);
    return true;
  }

  void TeardownCodecOnDecRunner() {
    if (codec_) {
      codec_->SetCallback(nullptr);
      codec_->Stop();
      codec_->Release();
      codec_.reset();
    }
    free_input_indices_.clear();
  }

  void DrainInputsOnDecRunner() {
    if (!codec_) {
      return;
    }
    while (!free_input_indices_.empty() && !pending_frames_.empty()) {
      const size_t idx = free_input_indices_.front();
      auto frame = pending_frames_.front();

      std::shared_ptr<media::CodecBuffer> buf;
      if (codec_->GetInputBuffer(idx, buf) != OK || !buf) {
        free_input_indices_.pop_front();
        continue;
      }

      const size_t payload_size = frame->size();
      if (buf->capacity() < payload_size) {
        buf->EnsureCapacity(payload_size, false);
      }
      if (buf->capacity() < payload_size) {
        pending_frames_.pop_front();
        continue;
      }

      std::memcpy(buf->base(), frame->data(), payload_size);
      buf->SetRange(0, payload_size);

      auto sample_meta = media::MediaMeta::CreatePtr(
          media::MediaType::AUDIO, media::MediaMeta::FormatType::kSample);
      if (frame->meta()) {
        sample_meta->SetPts(frame->meta()->pts());
        sample_meta->SetDts(frame->meta()->dts());
      }
      buf->format() = std::move(sample_meta);

      free_input_indices_.pop_front();
      pending_frames_.pop_front();

      const status_t err = codec_->QueueInputBuffer(idx);
      if (err != OK) {
        AVE_LOG(LS_WARNING)
            << "AirPlayPipeline: audio QueueInputBuffer failed: "
            << StatusToString(err);
      }
    }
  }

  void HandleOutputBufferOnDecRunner(size_t index) {
    std::shared_ptr<media::CodecBuffer> out_buf;
    if (codec_->GetOutputBuffer(index, out_buf) != OK) {
      codec_->ReleaseOutputBuffer(index, false);
      return;
    }

    if (out_buf && out_buf->format() && out_buf->format()->eos()) {
      codec_->ReleaseOutputBuffer(index, false);
      return;
    }

    if (on_decoded_) {
      on_decoded_();
    }

    std::vector<uint8_t> pcm16;
    uint32_t sample_rate = configured_sample_rate_;
    media::ChannelLayout layout = configured_channel_layout_;

    if (out_buf && out_buf->size() > 0) {
      media::CodecId pcm_codec = media::CodecId::AVE_CODEC_ID_PCM_S16LE;
      if (auto fmt = out_buf->format()) {
        if (fmt->codec() != media::CodecId::AVE_CODEC_ID_NONE) {
          pcm_codec = fmt->codec();
        }
        if (fmt->sample_rate() > 0 && fmt->sample_rate() < 1000000) {
          sample_rate = fmt->sample_rate();
        }
        if (fmt->channel_layout() != media::CHANNEL_LAYOUT_NONE) {
          layout = fmt->channel_layout();
        }
      }
      const float gain = volume_gain_ != nullptr
                             ? volume_gain_->load(std::memory_order_acquire)
                             : 1.0f;
      ConvertToPcm16LeWithGain(out_buf->data(), out_buf->size(), pcm_codec,
                               gain, &pcm16);
    }

    codec_->ReleaseOutputBuffer(index, false);

    if (!pcm16.empty()) {
      EnqueueAudioPlayout(std::move(pcm16), sample_rate, layout);
    }
  }

  void EnqueueAudioPlayout(std::vector<uint8_t> pcm16,
                           uint32_t sample_rate,
                           media::ChannelLayout layout) {
    if (!audio_device_ || stopping_.load() || !out_runner_) {
      return;
    }
    if (queued_chunks_.load() >= kMaxQueuedAudioChunks) {
      return;
    }
    queued_chunks_.fetch_add(1);
    out_runner_->PostTask(
        [this, data = std::move(pcm16), sample_rate, layout]() mutable {
          queued_chunks_.fetch_sub(1);
          if (stopping_.load()) {
            return;
          }
          WritePcmOnOutRunner(data, sample_rate, layout);
        });
  }

  void WritePcmOnOutRunner(const std::vector<uint8_t>& pcm16,
                           uint32_t sample_rate,
                           media::ChannelLayout layout) {
    if (!audio_device_ || pcm16.empty()) {
      return;
    }
    if (sample_rate == 0) {
      sample_rate = kDefaultAirPlayAudioSampleRate;
    }
    if (layout == media::CHANNEL_LAYOUT_NONE) {
      layout = media::CHANNEL_LAYOUT_STEREO;
    }

    if (!audio_track_ || track_sample_rate_ != sample_rate ||
        track_channel_layout_ != layout) {
      CloseAudioTrackOnOutRunner();
      auto track = audio_device_->CreateAudioTrack();
      if (!track) {
        return;
      }
      media::audio_config_t cfg = media::DefaultAudioConfig;
      cfg.sample_rate = sample_rate;
      cfg.channel_layout = layout;
      cfg.format = media::AUDIO_FORMAT_PCM_16_BIT;
      cfg.frame_size =
          static_cast<uint32_t>(media::ChannelLayoutToChannelCount(layout) * 2);

      if (track->Open(cfg) != OK || track->Start() != OK) {
        track->Close();
        return;
      }
      audio_track_ = std::move(track);
      track_sample_rate_ = sample_rate;
      track_channel_layout_ = layout;
      AVE_LOG(LS_INFO) << "AirPlayPipeline: AudioTrack started " << sample_rate
                       << "Hz ch="
                       << media::ChannelLayoutToChannelCount(layout);
    }

    size_t offset = 0;
    int zero_retries = 0;
    while (offset < pcm16.size() && !stopping_.load()) {
      const ssize_t written = audio_track_->Write(
          pcm16.data() + offset, pcm16.size() - offset, /*blocking=*/false);
      if (written > 0) {
        offset += static_cast<size_t>(written);
        zero_retries = 0;
      } else if (written == 0) {
        if (++zero_retries > kAudioWriteZeroRetries) {
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      } else {
        break;
      }
    }

    if (offset > 0 && on_played_) {
      on_played_();
    }
  }

  void CloseAudioTrackOnOutRunner() {
    if (audio_track_) {
      audio_track_->Stop();
      audio_track_->Close();
      audio_track_.reset();
    }
    track_sample_rate_ = 0;
    track_channel_layout_ = media::CHANNEL_LAYOUT_NONE;
  }

  std::shared_ptr<media::CodecFactory> codec_factory_;
  std::shared_ptr<media::AudioDevice> audio_device_;
  const std::atomic<float>* volume_gain_;
  std::atomic<bool> freerun_{true};
  std::atomic<bool> stopping_{false};
  std::atomic<int> queued_chunks_{0};
  std::function<void()> on_decoded_;
  std::function<void()> on_played_;
  std::unique_ptr<base::TaskRunner> dec_runner_;
  std::unique_ptr<base::TaskRunner> out_runner_;

  std::shared_ptr<media::MediaMeta> current_format_;
  std::shared_ptr<media::Codec> codec_;
  uint32_t configured_sample_rate_ = kDefaultAirPlayAudioSampleRate;
  media::ChannelLayout configured_channel_layout_ =
      media::CHANNEL_LAYOUT_STEREO;
  std::deque<size_t> free_input_indices_;
  std::deque<std::shared_ptr<media::MediaFrame>> pending_frames_;

  std::shared_ptr<media::AudioTrack> audio_track_;
  uint32_t track_sample_rate_ = 0;
  media::ChannelLayout track_channel_layout_ = media::CHANNEL_LAYOUT_NONE;
};

// =============================================================================
// AirPlayPipeline
// =============================================================================
AirPlayPipeline::AirPlayPipeline(AirPlayPipelineConfig config)
    : config_(std::move(config)) {
  if (config_.task_runner_factory != nullptr) {
    task_runner_factory_ = config_.task_runner_factory;
  } else {
    owned_task_runner_factory_ = base::CreateDefaultTaskRunnerFactory();
    task_runner_factory_ = owned_task_runner_factory_.get();
  }
}

AirPlayPipeline::~AirPlayPipeline() {
  Stop();
}

void AirPlayPipeline::SetListener(Listener* listener) {
  std::scoped_lock lock(mutex_);
  listener_ = listener;
}

void AirPlayPipeline::SetVideoRender(
    std::shared_ptr<media::VideoRender> video_render) {
  VideoDecoderPlayer* vp = nullptr;
  {
    std::scoped_lock lock(mutex_);
    config_.video_render = video_render;
    vp = video_player_.get();
  }
  if (vp != nullptr) {
    vp->SetVideoRender(std::move(video_render));
  }
}

void AirPlayPipeline::SetFreerun(bool freerun) {
  std::scoped_lock lock(mutex_);
  config_.freerun = freerun;
  if (video_player_) {
    video_player_->SetFreerun(freerun);
  }
  if (audio_player_) {
    audio_player_->SetFreerun(freerun);
  }
}

bool AirPlayPipeline::freerun() const {
  std::scoped_lock lock(mutex_);
  return config_.freerun;
}

void AirPlayPipeline::SetVolumeDb(float volume_db) {
  volume_db_.store(volume_db, std::memory_order_release);
  float gain = 1.0f;
  if (volume_db <= -144.0f) {
    gain = 0.0f;
  } else if (volume_db < 0.0f) {
    gain = std::clamp(std::pow(10.0f, volume_db / 20.0f), 0.0f, 1.0f);
  }
  volume_gain_.store(gain, std::memory_order_release);
}

status_t AirPlayPipeline::Start() {
  std::scoped_lock lock(mutex_);
  if (running_) {
    return OK;
  }

  stats_ = AirPlayMediaStats{};

  if (config_.codec_factory) {
    video_player_ = std::make_unique<VideoDecoderPlayer>(
        task_runner_factory_, config_.codec_factory, config_.video_render,
        config_.freerun,
        [this]() {
          std::scoped_lock sl(mutex_);
          ++stats_.video_frames_decoded;
        },
        [this]() {
          std::scoped_lock sl(mutex_);
          ++stats_.video_frames_rendered;
        });

    audio_player_ = std::make_unique<AudioDecoderPlayer>(
        task_runner_factory_, config_.codec_factory, config_.audio_device,
        &volume_gain_, config_.freerun,
        [this]() {
          std::scoped_lock sl(mutex_);
          ++stats_.audio_frames_decoded;
        },
        [this]() {
          std::scoped_lock sl(mutex_);
          ++stats_.audio_frames_played;
        });
  }

  running_ = true;
  return OK;
}

void AirPlayPipeline::Stop() {
  std::unique_ptr<VideoDecoderPlayer> vp;
  std::unique_ptr<AudioDecoderPlayer> ap;
  {
    std::scoped_lock lock(mutex_);
    if (!running_ && !video_player_ && !audio_player_) {
      return;
    }
    running_ = false;
    vp = std::move(video_player_);
    ap = std::move(audio_player_);
  }
  if (vp) {
    vp->Stop();
  }
  if (ap) {
    ap->Stop();
  }
}

bool AirPlayPipeline::IsRunning() const {
  std::scoped_lock lock(mutex_);
  return running_;
}

void AirPlayPipeline::OnVideoCodecConfig(const MirrorCodecConfig& config) {
  auto meta = media::MediaMeta::CreatePtr(media::MediaType::VIDEO,
                                          media::MediaMeta::FormatType::kTrack);
  meta->SetStreamType(media::MediaType::VIDEO);
  meta->SetCodec(config.codec_id);
  const char* mime = media::CodecIdToMime(config.codec_id);
  if (mime != nullptr) {
    meta->SetMime(mime);
  }
  if (config.width > 0) {
    meta->SetWidth(config.width);
  }
  if (config.height > 0) {
    meta->SetHeight(config.height);
  }
  if (!config.annexb_csd.empty()) {
    meta->SetPrivateData(static_cast<uint32_t>(config.annexb_csd.size()),
                         config.annexb_csd.data());
  }

  Listener* listener = nullptr;
  {
    std::scoped_lock lock(mutex_);
    if (!running_) {
      return;
    }
    stats_.video_width = config.width;
    stats_.video_height = config.height;
    stats_.video_mime = mime != nullptr ? mime : "";
    listener = listener_;
    if (video_player_) {
      video_player_->OnFormatChanged(meta);
    }
  }

  if (listener != nullptr) {
    listener->OnVideoFormatChanged(meta);
  }
}

void AirPlayPipeline::OnVideoFrame(const MirrorVideoFrame& frame,
                                   int64_t pts_us) {
  if (frame.data.empty()) {
    return;
  }

  auto media_frame = media::MediaFrame::CreateShared(frame.data.size(),
                                                     media::MediaType::VIDEO);
  std::memcpy(media_frame->data(), frame.data.data(), frame.data.size());
  media_frame->setRange(0, frame.data.size());
  media_frame->meta()->SetPts(base::Timestamp::Micros(pts_us));
  media_frame->meta()->SetDts(base::Timestamp::Micros(pts_us));

  Listener* listener = nullptr;
  {
    std::scoped_lock lock(mutex_);
    if (!running_) {
      return;
    }
    ++stats_.video_packets_received;
    ++stats_.video_frames_demuxed;
    stats_.video_bytes_received += frame.data.size();
    listener = listener_;
    if (video_player_) {
      video_player_->OnFrame(media_frame);
    }
  }

  if (listener != nullptr) {
    listener->OnVideoFrame(media_frame);
  }
}

void AirPlayPipeline::OnVideoPaused() {
  std::scoped_lock lock(mutex_);
  if (video_player_) {
    video_player_->OnDiscontinuity();
  }
}

void AirPlayPipeline::OnVideoResumed() {
  AVE_LOG(LS_INFO) << "AirPlayPipeline: video stream resumed";
}

void AirPlayPipeline::OnAudioFormatChanged(const AirPlayAudioFormat& format) {
  auto meta = media::MediaMeta::CreatePtr(media::MediaType::AUDIO,
                                          media::MediaMeta::FormatType::kTrack);
  meta->SetStreamType(media::MediaType::AUDIO);
  meta->SetCodec(format.codec_id);
  const char* mime = media::CodecIdToMime(format.codec_id);
  if (mime != nullptr) {
    meta->SetMime(mime);
  }
  meta->SetSampleRate(format.sample_rate);
  meta->SetChannelLayout(format.channels == 1 ? media::CHANNEL_LAYOUT_MONO
                                              : media::CHANNEL_LAYOUT_STEREO);
  meta->SetBitsPerSample(16);
  if (!format.extradata.empty()) {
    meta->SetPrivateData(static_cast<uint32_t>(format.extradata.size()),
                         format.extradata.data());
  }

  Listener* listener = nullptr;
  {
    std::scoped_lock lock(mutex_);
    if (!running_) {
      return;
    }
    stats_.audio_mime = mime != nullptr ? mime : "";
    listener = listener_;
    if (audio_player_) {
      audio_player_->OnFormatChanged(meta);
    }
  }

  if (listener != nullptr) {
    listener->OnAudioFormatChanged(meta);
  }
}

void AirPlayPipeline::OnAudioFrame(const AirPlayAudioFrame& frame) {
  if (frame.data.empty()) {
    return;
  }

  auto media_frame = media::MediaFrame::CreateShared(frame.data.size(),
                                                     media::MediaType::AUDIO);
  std::memcpy(media_frame->data(), frame.data.data(), frame.data.size());
  media_frame->setRange(0, frame.data.size());
  media_frame->meta()->SetPts(base::Timestamp::Micros(frame.pts_us));
  media_frame->meta()->SetDts(base::Timestamp::Micros(frame.pts_us));

  Listener* listener = nullptr;
  {
    std::scoped_lock lock(mutex_);
    if (!running_) {
      return;
    }
    ++stats_.audio_packets_received;
    stats_.audio_bytes_received += frame.data.size();
    listener = listener_;
    if (audio_player_) {
      audio_player_->OnFrame(media_frame);
    }
  }

  if (listener != nullptr) {
    listener->OnAudioFrame(media_frame);
  }
}

void AirPlayPipeline::FlushAudio() {
  std::scoped_lock lock(mutex_);
  if (audio_player_) {
    audio_player_->OnDiscontinuity();
  }
}

AirPlayMediaStats AirPlayPipeline::GetStats() const {
  std::scoped_lock lock(mutex_);
  return stats_;
}

}  // namespace airplay
}  // namespace cast
}  // namespace ave
