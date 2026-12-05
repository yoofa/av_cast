/*
 * miracast_pipeline.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/miracast/miracast_pipeline.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <thread>
#include <utility>
#include <vector>

#include "base/logging.h"
#include "base/net/async_udp_socket.h"
#include "base/net/socket.h"
#include "base/net/socket_address.h"
#include "base/net/socket_thread.h"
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
#include "media/modules/mpeg2ts/ts_parser.h"
#include "media/video/video_render.h"

namespace ave {
namespace cast {
namespace miracast {

namespace {

constexpr size_t kRtpMinHeaderSize = 12;
constexpr uint8_t kRtpVersion = 2;
constexpr uint8_t kRtpPayloadTypeMp2t = 33;
constexpr size_t kTsPacketSize = 188;
constexpr uint8_t kTsSyncByte = 0x47;

constexpr size_t kMaxPendingVideoFrames = 32;
constexpr size_t kMaxCachedGopFrames = 24;
constexpr size_t kMaxPendingAudioFrames = 24;
constexpr int kMaxQueuedAudioChunks = 16;
constexpr int kAudioWriteZeroRetries = 25;
constexpr uint32_t kDefaultMiracastAudioSampleRate = 48000;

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
    const auto ext_words = static_cast<uint16_t>(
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

media::CodecId ResolveCodecId(const media::MediaMeta& meta) {
  if (meta.codec() != media::CodecId::AVE_CODEC_ID_NONE) {
    return meta.codec();
  }
  const std::string& mime = meta.mime();
  if (mime.empty()) {
    return media::CodecId::AVE_CODEC_ID_NONE;
  }
  if (mime == media::MEDIA_MIMETYPE_VIDEO_AVC) {
    return media::CodecId::AVE_CODEC_ID_H264;
  }
  if (mime == media::MEDIA_MIMETYPE_VIDEO_HEVC) {
    return media::CodecId::AVE_CODEC_ID_HEVC;
  }
  if (mime == media::MEDIA_MIMETYPE_AUDIO_AAC ||
      mime == media::MEDIA_MIMETYPE_AUDIO_AAC_ADTS) {
    return media::CodecId::AVE_CODEC_ID_AAC;
  }
  if (mime == media::MEDIA_MIMETYPE_AUDIO_AC3) {
    return media::CodecId::AVE_CODEC_ID_AC3;
  }
  if (mime == media::MEDIA_MIMETYPE_AUDIO_EAC3) {
    return media::CodecId::AVE_CODEC_ID_EAC3;
  }
  if (mime == media::MEDIA_MIMETYPE_AUDIO_RAW) {
    return media::CodecId::AVE_CODEC_ID_PCM_S16BE;
  }
  return media::MimeToCodecId(mime.c_str());
}

bool IsRawPcmCodec(media::CodecId codec_id, const std::string& mime) {
  return mime == media::MEDIA_MIMETYPE_AUDIO_RAW ||
         codec_id == media::CodecId::AVE_CODEC_ID_PCM_S16LE ||
         codec_id == media::CodecId::AVE_CODEC_ID_PCM_S16BE ||
         codec_id == media::CodecId::AVE_CODEC_ID_PCM_S32LE ||
         codec_id == media::CodecId::AVE_CODEC_ID_PCM_F32LE;
}

std::shared_ptr<media::MediaMeta> BuildTrackMeta(
    const std::shared_ptr<media::MediaMeta>& src,
    media::MediaType media_type,
    media::CodecId codec_id) {
  auto dst = media::MediaMeta::CreatePtr(media_type,
                                         media::MediaMeta::FormatType::kTrack);
  dst->SetStreamType(media_type);
  dst->SetCodec(codec_id);
  if (src) {
    if (!src->mime().empty()) {
      dst->SetMime(src->mime().c_str());
    } else if (const char* mime = media::CodecIdToMime(codec_id)) {
      dst->SetMime(mime);
    }
    if (auto csd = src->private_data(); csd && !csd->empty()) {
      dst->SetPrivateData(static_cast<uint32_t>(csd->size()), csd->data());
    }
    if (media_type == media::MediaType::VIDEO) {
      if (src->width() > 0) {
        dst->SetWidth(src->width());
      }
      if (src->height() > 0) {
        dst->SetHeight(src->height());
      }
      if (src->fps() > 0) {
        dst->SetFrameRate(src->fps());
      }
    } else if (media_type == media::MediaType::AUDIO) {
      if (src->sample_rate() > 0 && src->sample_rate() < 1000000) {
        dst->SetSampleRate(src->sample_rate());
      }
      if (src->channel_layout() != media::CHANNEL_LAYOUT_NONE) {
        dst->SetChannelLayout(src->channel_layout());
      }
      if (src->bits_per_sample() > 0) {
        dst->SetBitsPerSample(src->bits_per_sample());
      }
    }
  } else if (const char* mime = media::CodecIdToMime(codec_id)) {
    dst->SetMime(mime);
  }
  return dst;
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

// Strips a 7-byte (no CRC) or 9-byte (with CRC) ADTS header from an AAC AU
// when an out-of-band AudioSpecificConfig (CSD) has already been supplied.
void StripAdtsHeaderIfPresent(const uint8_t** data,
                              size_t* size,
                              bool has_asc) {
  if (!has_asc || !data || !*data || !size || *size < 7) {
    return;
  }
  const uint8_t* ptr = *data;
  if (ptr[0] == 0xFF && (ptr[1] & 0xF0) == 0xF0) {
    const bool protection_absent = (ptr[1] & 0x01) != 0;
    const size_t header_len = protection_absent ? 7 : 9;
    if (*size > header_len) {
      *data += header_len;
      *size -= header_len;
    }
  }
}

void ConvertToPcm16Le(const uint8_t* src,
                      size_t src_size,
                      media::CodecId codec_id,
                      std::vector<uint8_t>* out) {
  out->clear();
  if (!src || src_size == 0) {
    return;
  }

  if (codec_id == media::CodecId::AVE_CODEC_ID_PCM_F32LE) {
    const size_t sample_count = src_size / sizeof(float);
    out->resize(sample_count * sizeof(int16_t));
    auto* dst = reinterpret_cast<int16_t*>(out->data());
    for (size_t i = 0; i < sample_count; ++i) {
      float sample = 0.0f;
      std::memcpy(&sample, src + i * sizeof(float), sizeof(float));
      const float clamped = std::clamp(sample, -1.0f, 1.0f);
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
      dst[i] = static_cast<int16_t>(sample >> 16);
    }
    return;
  }

  if (codec_id == media::CodecId::AVE_CODEC_ID_PCM_S16BE) {
    const size_t sample_count = src_size / 2;
    out->resize(sample_count * 2);
    for (size_t i = 0; i < sample_count; ++i) {
      (*out)[i * 2] = src[i * 2 + 1];
      (*out)[i * 2 + 1] = src[i * 2];
    }
    return;
  }

  // Default: already interleaved S16LE PCM.
  out->assign(src, src + src_size);
}

bool IsVideoKeyFrame(const uint8_t* data,
                     size_t size,
                     media::CodecId codec_id) {
  if (!data || size < 4) {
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
        const uint8_t nal_type = header & 0x1F;
        if (nal_type == 5) {
          return true;
        }
      } else if (codec_id == media::CodecId::AVE_CODEC_ID_HEVC) {
        const uint8_t nal_type = (header >> 1) & 0x3F;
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

std::unique_ptr<base::TaskRunner> CreateWorkerRunner(
    base::TaskRunnerFactory* factory,
    const char* name) {
  if (factory) {
    return std::make_unique<base::TaskRunner>(factory->CreateTaskRunner(
        name, base::TaskRunnerFactory::Priority::HIGH));
  }
  auto default_factory = base::CreateDefaultTaskRunnerFactory();
  return std::make_unique<base::TaskRunner>(default_factory->CreateTaskRunner(
      name, base::TaskRunnerFactory::Priority::HIGH));
}

}  // namespace

// =============================================================================
// VideoDecoderPlayer: asynchronous video decoding + rendering (freerun-aware)
// =============================================================================
class MiracastPipeline::VideoDecoderPlayer final : public media::CodecCallback {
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
        runner_(CreateWorkerRunner(task_runner_factory, "miracast_vdec")) {}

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
          // Reconfigure the decoder so hardware surface codecs (e.g.
          // AndroidNdkMediaCodec) bind the new surface cleanly.
          if (codec_) {
            TeardownCodecOnRunner();
          }
          pending_frames_.clear();
          if (!video_render_) {
            gop_cache_.clear();
            return;
          }
          // If frames arrived before the surface attached (e.g. while
          // CastActivity was launching), replay the cached contiguous GOP
          // starting from the latest IDR so rendering begins immediately.
          if (!gop_cache_.empty() && current_format_) {
            if (ConfigureCodecOnRunner()) {
              AVE_LOG(LS_INFO)
                  << "MiracastPipeline: replaying " << gop_cache_.size()
                  << " cached GOP frame(s) onto newly attached surface";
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
          AVE_LOG(LS_INFO) << "MiracastPipeline: video format changed, "
                              "reconfiguring decoder";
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
      // Drain any callback tasks queued just before SetCallback(nullptr).
      runner_->PostTaskAndWait([]() {});
      runner_.reset();
    }
  }

  // media::CodecCallback (invoked on Codec's internal thread).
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
    AVE_LOG(LS_INFO) << "MiracastPipeline: video decoder output format "
                     << format->width() << "x" << format->height();
  }

  void OnError(status_t error) override {
    AVE_LOG(LS_ERROR) << "MiracastPipeline: video decoder error "
                      << StatusToString(error);
  }

  void OnFrameRendered(std::shared_ptr<media::Message> /*notify*/) override {}

 private:
  void CacheFrameWithoutRenderOnRunner(
      const std::shared_ptr<media::MediaFrame>& frame) {
    if (!current_format_) {
      return;
    }
    const media::CodecId codec_id = ResolveCodecId(*current_format_);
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
      // Too many frames accumulated without a surface; drop the stale GOP so
      // we only replay a contiguous GOP up to live when the surface attaches.
      gop_cache_.clear();
    }
  }

  bool ShouldRenderVideoFrame(base::Timestamp /*pts*/) const {
    if (freerun_.load()) {
      return true;
    }
    // TODO(youfa): Plug shared media::AvSyncController pacing here once
    // AvSyncController is extracted from avp into media/.
    return true;
  }

  bool ConfigureCodecOnRunner() {
    if (!codec_factory_ || !current_format_) {
      return false;
    }
    const media::CodecId codec_id = ResolveCodecId(*current_format_);
    if (codec_id == media::CodecId::AVE_CODEC_ID_NONE) {
      return false;
    }

    auto track_meta =
        BuildTrackMeta(current_format_, media::MediaType::VIDEO, codec_id);
    auto cfg = std::make_shared<media::CodecConfig>();
    cfg->codec_id = codec_id;
    cfg->info.media_type = media::MediaType::VIDEO;
    cfg->info.mime = track_meta->mime();
    cfg->info.is_encoder = false;
    cfg->format = track_meta;
    cfg->video_render = video_render_;

    auto codec = codec_factory_->CreateCodec(*cfg);
    if (!codec) {
      AVE_LOG(LS_ERROR) << "MiracastPipeline: failed to create video decoder "
                        << "for mime=" << cfg->info.mime;
      return false;
    }

    codec->SetCallback(this);
    status_t err = codec->Configure(cfg);
    if (err != OK) {
      AVE_LOG(LS_ERROR) << "MiracastPipeline: video codec Configure failed: "
                        << StatusToString(err);
      codec->SetCallback(nullptr);
      codec->Release();
      return false;
    }

    // Store codec_ before Start() because SimpleCodec::Start() synchronously
    // emits initial OnInputBufferAvailable callbacks.
    codec_ = std::move(codec);
    free_input_indices_.clear();

    err = codec_->Start();
    if (err != OK) {
      AVE_LOG(LS_ERROR) << "MiracastPipeline: video codec Start failed: "
                        << StatusToString(err);
      TeardownCodecOnRunner();
      return false;
    }

    AVE_LOG(LS_INFO) << "MiracastPipeline: video decoder started mime="
                     << cfg->info.mime << " " << track_meta->width() << "x"
                     << track_meta->height()
                     << " freerun=" << (freerun_.load() ? "true" : "false");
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
        AVE_LOG(LS_WARNING) << "MiracastPipeline: video AU (" << payload_size
                            << " B) exceeds codec input capacity ("
                            << buf->capacity() << " B); dropping frame";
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

      status_t err = codec_->QueueInputBuffer(idx);
      if (err != OK) {
        AVE_LOG(LS_WARNING)
            << "MiracastPipeline: video QueueInputBuffer failed: "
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

    const base::Timestamp pts = (out_buf && out_buf->format())
                                    ? out_buf->format()->pts()
                                    : base::Timestamp::MinusInfinity();
    const bool should_render = ShouldRenderVideoFrame(pts);

    // Software decoders (e.g. FFmpegCodec) return raw pixels in CodecBuffer and
    // do not invoke VideoRender inside ReleaseOutputBuffer; hardware surface
    // codecs (e.g. AndroidNdkMediaCodec) return empty pixel data (size == 0)
    // and render directly to ANativeWindow on ReleaseOutputBuffer(index, true).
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

  // Accessed strictly on runner_.
  std::shared_ptr<media::MediaMeta> current_format_;
  std::shared_ptr<media::Codec> codec_;
  std::deque<size_t> free_input_indices_;
  std::deque<std::shared_ptr<media::MediaFrame>> pending_frames_;
  std::deque<std::shared_ptr<media::MediaFrame>> gop_cache_;
};

// =============================================================================
// AudioDecoderPlayer: asynchronous audio decoding + AudioTrack playback
// =============================================================================
class MiracastPipeline::AudioDecoderPlayer final : public media::CodecCallback {
 public:
  AudioDecoderPlayer(base::TaskRunnerFactory* task_runner_factory,
                     std::shared_ptr<media::CodecFactory> codec_factory,
                     std::shared_ptr<media::AudioDevice> audio_device,
                     bool freerun,
                     std::function<void()> on_decoded,
                     std::function<void()> on_played)
      : codec_factory_(std::move(codec_factory)),
        audio_device_(std::move(audio_device)),
        freerun_(freerun),
        on_decoded_(std::move(on_decoded)),
        on_played_(std::move(on_played)),
        dec_runner_(CreateWorkerRunner(task_runner_factory, "miracast_adec")),
        out_runner_(CreateWorkerRunner(task_runner_factory, "miracast_aout")) {}

  ~AudioDecoderPlayer() override { Stop(); }

  void SetFreerun(bool freerun) { freerun_.store(freerun); }
  bool freerun() const { return freerun_.load(); }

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
          (format->sample_rate() > 0 &&
           current_format_->sample_rate() != format->sample_rate()) ||
          (format->channel_layout() != media::CHANNEL_LAYOUT_NONE &&
           current_format_->channel_layout() != format->channel_layout()) ||
          !SamePrivateData(current_format_, format);
      current_format_ = format;
      if (changed && codec_) {
        AVE_LOG(LS_INFO) << "MiracastPipeline: audio format changed, "
                            "reconfiguring decoder";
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
      if (current_format_) {
        const media::CodecId codec_id = ResolveCodecId(*current_format_);
        if (IsRawPcmCodec(codec_id, current_format_->mime())) {
          HandleRawPcmFrameOnDecRunner(frame, codec_id);
          return;
        }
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

  // media::CodecCallback (invoked on Codec's internal thread).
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
    AVE_LOG(LS_INFO) << "MiracastPipeline: audio decoder output format "
                     << format->sample_rate() << "Hz ch="
                     << media::ChannelLayoutToChannelCount(
                            format->channel_layout());
  }

  void OnError(status_t error) override {
    AVE_LOG(LS_ERROR) << "MiracastPipeline: audio decoder error "
                      << StatusToString(error);
  }

  void OnFrameRendered(std::shared_ptr<media::Message> /*notify*/) override {}

 private:
  bool ConfigureCodecOnDecRunner() {
    if (!codec_factory_ || !current_format_) {
      return false;
    }
    const media::CodecId codec_id = ResolveCodecId(*current_format_);
    if (codec_id == media::CodecId::AVE_CODEC_ID_NONE) {
      return false;
    }

    auto track_meta =
        BuildTrackMeta(current_format_, media::MediaType::AUDIO, codec_id);
    if (track_meta->sample_rate() == 0) {
      track_meta->SetSampleRate(kDefaultMiracastAudioSampleRate);
    }
    if (track_meta->channel_layout() == media::CHANNEL_LAYOUT_NONE) {
      track_meta->SetChannelLayout(media::CHANNEL_LAYOUT_STEREO);
    }

    auto cfg = std::make_shared<media::CodecConfig>();
    cfg->codec_id = codec_id;
    cfg->info.media_type = media::MediaType::AUDIO;
    cfg->info.mime = track_meta->mime();
    cfg->info.is_encoder = false;
    cfg->format = track_meta;

    auto codec = codec_factory_->CreateCodec(*cfg);
    if (!codec) {
      AVE_LOG(LS_ERROR) << "MiracastPipeline: failed to create audio decoder "
                        << "for mime=" << cfg->info.mime;
      return false;
    }

    codec->SetCallback(this);
    status_t err = codec->Configure(cfg);
    if (err != OK) {
      AVE_LOG(LS_ERROR) << "MiracastPipeline: audio codec Configure failed: "
                        << StatusToString(err);
      codec->SetCallback(nullptr);
      codec->Release();
      return false;
    }

    configured_codec_id_ = codec_id;
    configured_has_asc_ =
        track_meta->private_data() && !track_meta->private_data()->empty();
    configured_sample_rate_ = track_meta->sample_rate();
    configured_channel_layout_ = track_meta->channel_layout();
    codec_ = std::move(codec);
    free_input_indices_.clear();

    err = codec_->Start();
    if (err != OK) {
      AVE_LOG(LS_ERROR) << "MiracastPipeline: audio codec Start failed: "
                        << StatusToString(err);
      TeardownCodecOnDecRunner();
      return false;
    }

    AVE_LOG(LS_INFO) << "MiracastPipeline: audio decoder started mime="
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
    configured_has_asc_ = false;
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

      const uint8_t* payload_data = frame->data();
      size_t payload_size = frame->size();
      if (configured_codec_id_ == media::CodecId::AVE_CODEC_ID_AAC) {
        StripAdtsHeaderIfPresent(&payload_data, &payload_size,
                                 configured_has_asc_);
      }

      if (buf->capacity() < payload_size) {
        buf->EnsureCapacity(payload_size, false);
      }
      if (buf->capacity() < payload_size) {
        AVE_LOG(LS_WARNING) << "MiracastPipeline: audio AU (" << payload_size
                            << " B) exceeds codec input capacity ("
                            << buf->capacity() << " B); dropping frame";
        pending_frames_.pop_front();
        continue;
      }

      std::memcpy(buf->base(), payload_data, payload_size);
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

      status_t err = codec_->QueueInputBuffer(idx);
      if (err != OK) {
        AVE_LOG(LS_WARNING)
            << "MiracastPipeline: audio QueueInputBuffer failed: "
            << StatusToString(err);
      }
    }
  }

  void HandleRawPcmFrameOnDecRunner(
      const std::shared_ptr<media::MediaFrame>& frame,
      media::CodecId codec_id) {
    if (on_decoded_) {
      on_decoded_();
    }
    const uint32_t sample_rate =
        (current_format_ && current_format_->sample_rate() > 0 &&
         current_format_->sample_rate() < 1000000)
            ? current_format_->sample_rate()
            : kDefaultMiracastAudioSampleRate;
    const media::ChannelLayout layout =
        (current_format_ &&
         current_format_->channel_layout() != media::CHANNEL_LAYOUT_NONE)
            ? current_format_->channel_layout()
            : media::CHANNEL_LAYOUT_STEREO;

    std::vector<uint8_t> pcm16;
    ConvertToPcm16Le(frame->data(), frame->size(), codec_id, &pcm16);
    EnqueueAudioPlayout(std::move(pcm16), sample_rate, layout);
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
      ConvertToPcm16Le(out_buf->data(), out_buf->size(), pcm_codec, &pcm16);
    }

    // Release codec buffer immediately before handing PCM to audio playout.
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
      // Bound live Miracast audio latency if output sink stalls.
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
      sample_rate = kDefaultMiracastAudioSampleRate;
    }
    if (layout == media::CHANNEL_LAYOUT_NONE) {
      layout = media::CHANNEL_LAYOUT_STEREO;
    }

    if (!audio_track_ || track_sample_rate_ != sample_rate ||
        track_channel_layout_ != layout) {
      CloseAudioTrackOnOutRunner();
      auto track = audio_device_->CreateAudioTrack();
      if (!track) {
        AVE_LOG(LS_ERROR) << "MiracastPipeline: CreateAudioTrack returned null";
        return;
      }
      media::audio_config_t cfg = media::DefaultAudioConfig;
      cfg.sample_rate = sample_rate;
      cfg.channel_layout = layout;
      cfg.format = media::AUDIO_FORMAT_PCM_16_BIT;
      cfg.frame_size =
          static_cast<uint32_t>(media::ChannelLayoutToChannelCount(layout) * 2);

      status_t err = track->Open(cfg);
      if (err != OK) {
        AVE_LOG(LS_ERROR) << "MiracastPipeline: AudioTrack::Open failed ("
                          << err << ") rate=" << sample_rate << " ch="
                          << media::ChannelLayoutToChannelCount(layout);
        track->Close();
        return;
      }
      err = track->Start();
      if (err != OK) {
        AVE_LOG(LS_ERROR) << "MiracastPipeline: AudioTrack::Start failed ("
                          << err << ")";
        track->Close();
        return;
      }
      audio_track_ = std::move(track);
      track_sample_rate_ = sample_rate;
      track_channel_layout_ = layout;
      AVE_LOG(LS_INFO) << "MiracastPipeline: AudioTrack started " << sample_rate
                       << "Hz ch=" << media::ChannelLayoutToChannelCount(layout)
                       << " PCM_16_BIT freerun="
                       << (freerun_.load() ? "true" : "false");
    }

    // Write PCM bytes with non-blocking retries so Stop() can always preempt
    // within <= 2ms while keeping all AudioTrack calls serialized on
    // out_runner_.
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
        AVE_LOG(LS_WARNING)
            << "MiracastPipeline: AudioTrack::Write error=" << written;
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
  std::atomic<bool> freerun_{true};
  std::atomic<bool> stopping_{false};
  std::atomic<int> queued_chunks_{0};
  std::function<void()> on_decoded_;
  std::function<void()> on_played_;
  std::unique_ptr<base::TaskRunner> dec_runner_;
  std::unique_ptr<base::TaskRunner> out_runner_;

  // Accessed strictly on dec_runner_.
  std::shared_ptr<media::MediaMeta> current_format_;
  std::shared_ptr<media::Codec> codec_;
  media::CodecId configured_codec_id_ = media::CodecId::AVE_CODEC_ID_NONE;
  bool configured_has_asc_ = false;
  uint32_t configured_sample_rate_ = kDefaultMiracastAudioSampleRate;
  media::ChannelLayout configured_channel_layout_ =
      media::CHANNEL_LAYOUT_STEREO;
  std::deque<size_t> free_input_indices_;
  std::deque<std::shared_ptr<media::MediaFrame>> pending_frames_;

  // Accessed strictly on out_runner_.
  std::shared_ptr<media::AudioTrack> audio_track_;
  uint32_t track_sample_rate_ = 0;
  media::ChannelLayout track_channel_layout_ = media::CHANNEL_LAYOUT_NONE;
};

// =============================================================================
// MiracastPipeline
// =============================================================================

MiracastPipeline::MiracastPipeline(MiracastPipelineConfig config)
    : config_(std::move(config)),
      alive_(std::make_shared<std::atomic<bool>>(true)) {
  if (config_.io_thread) {
    io_thread_ = config_.io_thread;
  } else {
    owned_io_thread_ = std::make_unique<base::net::SocketThread>();
    owned_io_thread_->Start();
    io_thread_ = owned_io_thread_.get();
  }

  if (config_.task_runner_factory) {
    task_runner_factory_ = config_.task_runner_factory;
  } else {
    owned_task_runner_factory_ = base::CreateDefaultTaskRunnerFactory();
    task_runner_factory_ = owned_task_runner_factory_.get();
  }
  demux_runner_ = CreateWorkerRunner(task_runner_factory_, "miracast_demux");
}

MiracastPipeline::~MiracastPipeline() {
  Stop();
  alive_->store(false);
  demux_runner_.reset();
  if (owned_io_thread_) {
    owned_io_thread_->Stop();
    owned_io_thread_.reset();
  }
  io_thread_ = nullptr;
}

void MiracastPipeline::RunOnIoThreadSync(std::function<void()> task) {
  if (!io_thread_) {
    return;
  }
  if (io_thread_->IsCurrent()) {
    task();
  } else {
    io_thread_->Invoke(std::move(task));
  }
}

void MiracastPipeline::RunOnDemuxRunnerSync(std::function<void()> task) {
  if (!demux_runner_) {
    return;
  }
  if (demux_runner_->IsCurrent()) {
    task();
  } else {
    demux_runner_->PostTaskAndWait(std::move(task));
  }
}

void MiracastPipeline::SetListener(Listener* listener) {
  RunOnDemuxRunnerSync([this, listener]() { listener_ = listener; });
}

void MiracastPipeline::SetVideoRender(
    std::shared_ptr<media::VideoRender> video_render) {
  RunOnDemuxRunnerSync([this, render = std::move(video_render)]() mutable {
    config_.video_render = render;
    if (video_player_) {
      video_player_->SetVideoRender(std::move(render));
    }
  });
}

void MiracastPipeline::SetFreerun(bool freerun) {
  RunOnDemuxRunnerSync([this, freerun]() {
    {
      std::scoped_lock lock(stats_mutex_);
      config_.freerun = freerun;
    }
    if (video_player_) {
      video_player_->SetFreerun(freerun);
    }
    if (audio_player_) {
      audio_player_->SetFreerun(freerun);
    }
  });
}

bool MiracastPipeline::freerun() const {
  std::scoped_lock lock(stats_mutex_);
  return config_.freerun;
}

void MiracastPipeline::EnsurePlayersCreatedOnThread() {
  if (!video_player_ && config_.codec_factory) {
    video_player_ = std::make_unique<VideoDecoderPlayer>(
        task_runner_factory_, config_.codec_factory, config_.video_render,
        config_.freerun,
        [this]() {
          std::scoped_lock lock(stats_mutex_);
          stats_.video_frames_decoded += 1;
        },
        [this]() {
          std::scoped_lock lock(stats_mutex_);
          stats_.video_frames_rendered += 1;
        });
  }
  if (!audio_player_ && (config_.codec_factory || config_.audio_device)) {
    audio_player_ = std::make_unique<AudioDecoderPlayer>(
        task_runner_factory_, config_.codec_factory, config_.audio_device,
        config_.freerun,
        [this]() {
          std::scoped_lock lock(stats_mutex_);
          stats_.audio_frames_decoded += 1;
        },
        [this]() {
          std::scoped_lock lock(stats_mutex_);
          stats_.audio_frames_played += 1;
        });
  }
}

void MiracastPipeline::StopPlayersOnThread() {
  if (video_player_) {
    video_player_->Stop();
    video_player_.reset();
  }
  if (audio_player_) {
    audio_player_->Stop();
    audio_player_.reset();
  }
}

status_t MiracastPipeline::Start() {
  if (!io_thread_ || !demux_runner_) {
    return NO_INIT;
  }

  bool already_running = false;
  RunOnIoThreadSync([this, &already_running]() {
    already_running = (udp_socket_ != nullptr);
  });
  if (already_running) {
    return OK;
  }

  // Initialize demuxer and players on demux_runner_ before binding the UDP
  // socket so the first datagram delivered from io_thread_ finds them ready.
  RunOnDemuxRunnerSync([this]() {
    ts_parser_ = std::make_unique<media::mpeg2ts::TSParser>();
    EnsurePlayersCreatedOnThread();
    has_last_seq_ = false;
    last_seq_ = 0;
    video_format_reported_ = false;
    audio_format_reported_ = false;
  });

  status_t result = OK;
  uint16_t bound_port = 0;
  RunOnIoThreadSync([this, &result, &bound_port]() {
    if (udp_socket_) {
      bound_port = udp_socket_->GetLocalAddress().port();
      result = OK;
      return;
    }

    base::net::Socket* raw_socket =
        io_thread_->socket_server()->CreateSocket(AF_INET, SOCK_DGRAM);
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
    bound_port = udp_socket_->GetLocalAddress().port();
    result = OK;
  });

  if (result != OK) {
    RunOnDemuxRunnerSync([this]() {
      StopPlayersOnThread();
      ts_parser_.reset();
    });
    return result;
  }

  {
    std::scoped_lock lock(stats_mutex_);
    stats_ = {};
    stats_.local_rtp_port = bound_port;
    running_ = true;
  }

  AVE_LOG(LS_INFO) << "MiracastPipeline: listening for RTP/MP2T on UDP port "
                   << bound_port
                   << " decode=" << (config_.codec_factory ? "on" : "off")
                   << " freerun=" << (config_.freerun ? "true" : "false");
  return OK;
}

void MiracastPipeline::Stop() {
  // 1. Detach and close the UDP socket synchronously on io_thread_ first so no
  //    further OnUdpRead/OnUdpClose tasks are posted to demux_runner_.
  RunOnIoThreadSync([this]() {
    if (udp_socket_) {
      udp_socket_->SignalReadPacket.disconnect(this);
      udp_socket_->SignalClose.disconnect(this);
      udp_socket_->Close();
      udp_socket_.reset();
    }
  });

  // 2. Drain any in-flight datagram tasks and tear down demuxer/players on
  //    demux_runner_.
  RunOnDemuxRunnerSync([this]() {
    StopPlayersOnThread();
    if (ts_parser_) {
      ts_parser_->SignalEOS(media::ERROR_END_OF_STREAM);
      ts_parser_.reset();
    }
    has_last_seq_ = false;
    last_seq_ = 0;
    video_format_reported_ = false;
    audio_format_reported_ = false;

    {
      std::scoped_lock lock(stats_mutex_);
      running_ = false;
      stats_.local_rtp_port = 0;
    }
  });
}

bool MiracastPipeline::IsRunning() const {
  std::scoped_lock lock(stats_mutex_);
  return running_;
}

uint16_t MiracastPipeline::local_rtp_port() const {
  std::scoped_lock lock(stats_mutex_);
  return stats_.local_rtp_port;
}

MiracastMediaStats MiracastPipeline::GetStats() const {
  std::scoped_lock lock(stats_mutex_);
  return stats_;
}

status_t MiracastPipeline::FeedRtpPacket(const uint8_t* data, size_t size) {
  if (!data || size == 0) {
    return BAD_VALUE;
  }
  status_t res = OK;
  RunOnDemuxRunnerSync([this, data, size, &res]() {
    if (!ts_parser_) {
      ts_parser_ = std::make_unique<media::mpeg2ts::TSParser>();
    }
    EnsurePlayersCreatedOnThread();
    res = ProcessDatagramOnThread(data, size);
  });
  return res;
}

void MiracastPipeline::OnUdpRead(base::net::AsyncPacketSocket* /*socket*/,
                                 const uint8_t* data,
                                 size_t size,
                                 const base::net::SocketAddress& /*remote*/,
                                 int64_t /*timestamp_us*/) {
  if (!data || size == 0 || !demux_runner_ || !alive_->load()) {
    return;
  }
  // Keep io_thread_ purely for non-blocking socket I/O: hand off datagram
  // depacketization and MPEG-2 TS demuxing to demux_runner_.
  auto alive = alive_;
  std::vector<uint8_t> packet(data, data + size);
  demux_runner_->PostTask([this, alive, pkt = std::move(packet)]() {
    if (!alive->load()) {
      return;
    }
    ProcessDatagramOnThread(pkt.data(), pkt.size());
  });
}

void MiracastPipeline::OnUdpClose(base::net::AsyncPacketSocket* /*socket*/,
                                  int32_t error) {
  AVE_LOG(LS_WARNING) << "MiracastPipeline: UDP socket closed error=" << error;
  if (!demux_runner_ || !alive_->load() || error == 0) {
    return;
  }
  auto alive = alive_;
  demux_runner_->PostTask([this, alive]() {
    if (!alive->load()) {
      return;
    }
    if (listener_) {
      listener_->OnPipelineError(FAILED_TRANSACTION);
    }
  });
}

status_t MiracastPipeline::ProcessDatagramOnThread(const uint8_t* data,
                                                   size_t size) {
  if (!data || size == 0 || !ts_parser_) {
    return BAD_VALUE;
  }

  {
    std::scoped_lock lock(stats_mutex_);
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
    const auto expected = static_cast<uint16_t>(last_seq_ + 1);
    const auto diff = static_cast<uint16_t>(rtp.sequence_number - expected);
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
    std::scoped_lock lock(stats_mutex_);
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
      std::scoped_lock lock(stats_mutex_);
      stats_.ts_packets_parsed += parsed_count;
    }
    DrainDemuxedFramesOnThread();
  }
}

void MiracastPipeline::DrainDemuxedFramesOnThread() {
  if (!ts_parser_) {
    return;
  }

  auto report_video_format =
      [this](const std::shared_ptr<media::MediaMeta>& fmt) {
        if (!fmt) {
          return;
        }
        const bool has_real_info =
            fmt->width() > 0 || fmt->height() > 0 || !fmt->mime().empty();
        if (!has_real_info) {
          return;
        }
        bool should_report = !video_format_reported_;
        {
          std::scoped_lock lock(stats_mutex_);
          if ((fmt->width() > 0 && fmt->width() != stats_.video_width) ||
              (fmt->height() > 0 && fmt->height() != stats_.video_height) ||
              (!fmt->mime().empty() && fmt->mime() != stats_.video_mime)) {
            should_report = true;
          }
          if (should_report) {
            stats_.video_width = fmt->width();
            stats_.video_height = fmt->height();
            stats_.video_mime = fmt->mime();
          }
        }
        if (should_report) {
          video_format_reported_ = true;
          if (video_player_) {
            video_player_->OnFormatChanged(fmt);
          }
          if (listener_) {
            listener_->OnVideoFormatChanged(fmt);
          }
        }
      };

  auto report_audio_format =
      [this](const std::shared_ptr<media::MediaMeta>& fmt) {
        if (!fmt) {
          return;
        }
        const bool has_real_info =
            !fmt->mime().empty() ||
            (fmt->sample_rate() > 0 && fmt->sample_rate() < 1000000);
        if (!has_real_info) {
          return;
        }
        bool should_report = !audio_format_reported_;
        {
          std::scoped_lock lock(stats_mutex_);
          if (!fmt->mime().empty() && fmt->mime() != stats_.audio_mime) {
            should_report = true;
          }
          if (should_report) {
            stats_.audio_mime = fmt->mime();
          }
        }
        if (should_report) {
          audio_format_reported_ = true;
          if (audio_player_) {
            audio_player_->OnFormatChanged(fmt);
          }
          if (listener_) {
            listener_->OnAudioFormatChanged(fmt);
          }
        }
      };

  // Drain video access units without ever blocking on PacketSource.
  auto video_source = ts_parser_->GetSource(media::mpeg2ts::TSParser::VIDEO);
  if (video_source) {
    report_video_format(video_source->GetFormat());

    status_t final_res = OK;
    while (video_source->HasBufferAvailable(&final_res)) {
      std::shared_ptr<media::MediaFrame> frame;
      status_t err = video_source->DequeueAccessUnit(frame);
      if (err == OK && frame) {
        // Re-check format because TSParser/ESQueue populates SPS/PPS and
        // resolution when dequeuing the first access unit.
        report_video_format(video_source->GetFormat());
        {
          std::scoped_lock lock(stats_mutex_);
          stats_.video_frames_demuxed += 1;
        }
        if (video_player_) {
          video_player_->OnFrame(frame);
        }
        if (listener_) {
          listener_->OnVideoFrame(frame);
        }
      } else if (err == media::INFO_DISCONTINUITY) {
        video_format_reported_ = false;
        if (video_player_) {
          video_player_->OnDiscontinuity();
        }
      } else {
        break;
      }
    }
  }

  // Drain audio access units without blocking.
  auto audio_source = ts_parser_->GetSource(media::mpeg2ts::TSParser::AUDIO);
  if (audio_source) {
    report_audio_format(audio_source->GetFormat());

    status_t final_res = OK;
    while (audio_source->HasBufferAvailable(&final_res)) {
      std::shared_ptr<media::MediaFrame> frame;
      status_t err = audio_source->DequeueAccessUnit(frame);
      if (err == OK && frame) {
        report_audio_format(audio_source->GetFormat());
        {
          std::scoped_lock lock(stats_mutex_);
          stats_.audio_frames_demuxed += 1;
        }
        if (audio_player_) {
          audio_player_->OnFrame(frame);
        }
        if (listener_) {
          listener_->OnAudioFrame(frame);
        }
      } else if (err == media::INFO_DISCONTINUITY) {
        audio_format_reported_ = false;
        if (audio_player_) {
          audio_player_->OnDiscontinuity();
        }
      } else {
        break;
      }
    }
  }
}

}  // namespace miracast
}  // namespace cast
}  // namespace ave
