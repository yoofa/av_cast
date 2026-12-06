/*
 * airplay_session.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/airplay/airplay_session.h"

#include <cstdio>
#include <cstring>
#include <sstream>
#include <utility>
#include <vector>

#include "av_cast/airplay/plist.h"
#include "base/logging.h"
#include "media/foundation/media_mimes.h"

namespace ave {
namespace cast {
namespace airplay {

namespace {

constexpr const char* kBinaryPlistMime = "application/x-apple-binary-plist";
constexpr const char* kOctetStreamMime = "application/octet-stream";

std::string StripUrlQuery(const std::string& url) {
  const size_t q = url.find('?');
  return (q == std::string::npos) ? url : url.substr(0, q);
}

int32_t ParseFlushSeq(const std::string& rtp_info) {
  const size_t pos = rtp_info.find("seq=");
  if (pos == std::string::npos) {
    return -1;
  }
  const char* start = rtp_info.c_str() + pos + 4;
  char* end = nullptr;
  const long val = std::strtol(start, &end, 10);
  if (end == start || val < 0) {
    return -1;
  }
  return static_cast<int32_t>(val & 0xFFFF);
}

}  // namespace

AirPlaySession::AirPlaySession(uint64_t conn_id,
                               const base::net::SocketAddress& remote_addr,
                               AirPlayConfig config,
                               const AirPlayCapabilities* capabilities,
                               const Ed25519KeyPair* server_identity,
                               base::net::SocketThread* io_thread,
                               base::TaskRunnerFactory* task_runner_factory,
                               AirPlayPipeline* pipeline,
                               Callbacks callbacks)
    : conn_id_(conn_id),
      remote_addr_(remote_addr),
      config_(std::move(config)),
      capabilities_(capabilities),
      io_thread_(io_thread),
      task_runner_factory_(task_runner_factory),
      pipeline_(pipeline),
      callbacks_(std::move(callbacks)),
      pairing_(server_identity) {
  client_info_.remote_ip = remote_addr.ipaddr().ToString();
}

AirPlaySession::~AirPlaySession() {
  Close();
}

void AirPlaySession::Close() {
  StopVideo();
  StopAudio();
  StopTiming();
  if (client_notified_) {
    client_notified_ = false;
    if (callbacks_.on_client_disconnected) {
      callbacks_.on_client_disconnected(client_info_);
    }
  }
}

AirPlayResponse AirPlaySession::MakeBaseResponse(const AirPlayRequest& req,
                                                 int status_code,
                                                 const char* reason) const {
  AirPlayResponse resp;
  resp.protocol = req.protocol.empty() ? "RTSP/1.0" : req.protocol;
  resp.status_code = status_code;
  resp.reason = reason;
  resp.SetHeader("Server", "AirTunes/" + config_.source_version);
  const std::string cseq = req.GetHeader("CSeq");
  if (!cseq.empty()) {
    resp.SetHeader("CSeq", cseq);
  }
  return resp;
}

AirPlayResponse AirPlaySession::HandleRequest(const AirPlayRequest& request) {
  const std::string path = StripUrlQuery(request.url);
  AVE_LOG(LS_INFO) << "AirPlaySession #" << conn_id_ << ": " << request.method
                   << " " << path << " (" << request.body.size() << " B)";

  if (request.method == "GET" && path == "/info") {
    return HandleGetInfo(request);
  }
  if (request.method == "POST" && path == "/pair-setup") {
    return HandlePairSetup(request);
  }
  if (request.method == "POST" && path == "/pair-verify") {
    return HandlePairVerify(request);
  }
  if (request.method == "POST" && path == "/fp-setup") {
    return HandleFpSetup(request);
  }
  if (request.method == "OPTIONS") {
    return HandleOptions(request);
  }
  if (request.method == "SETUP") {
    return HandleSetup(request);
  }
  if (request.method == "RECORD") {
    return HandleRecord(request);
  }
  if (request.method == "GET_PARAMETER") {
    return HandleGetParameter(request);
  }
  if (request.method == "SET_PARAMETER") {
    return HandleSetParameter(request);
  }
  if (request.method == "FLUSH") {
    return HandleFlush(request);
  }
  if (request.method == "TEARDOWN") {
    return HandleTeardown(request);
  }
  if (request.method == "POST" &&
      (path == "/feedback" || path == "/audioMode" || path == "/command" ||
       path == "/auth-setup")) {
    return MakeBaseResponse(request, 200, "OK");
  }

  AVE_LOG(LS_WARNING) << "AirPlaySession #" << conn_id_
                      << " unhandled request: " << request.method << " "
                      << path;
  return MakeBaseResponse(request, 200, "OK");
}

AirPlayResponse AirPlaySession::HandleGetInfo(const AirPlayRequest& req) {
  bool include_txt_airplay = false;
  bool include_txt_raop = false;
  bool txt_only = false;

  if (!req.body.empty()) {
    PlistValue req_plist;
    if (PlistValue::FromBinary(req.body.data(), req.body.size(), &req_plist) ==
            OK &&
        req_plist.is_dict()) {
      const PlistValue* qual = req_plist.Find("qualifier");
      if (qual != nullptr && qual->is_array()) {
        txt_only = true;
        for (const auto& entry : qual->AsArray()) {
          if (entry.is_string()) {
            if (entry.AsString() == "txtAirPlay") {
              include_txt_airplay = true;
            } else if (entry.AsString() == "txtRAOP") {
              include_txt_raop = true;
            }
          }
        }
      }
    }
  }

  const PlistValue info = capabilities_->BuildInfoPlist(
      include_txt_airplay, include_txt_raop, txt_only, volume_db_);
  AirPlayResponse resp = MakeBaseResponse(req, 200, "OK");
  resp.SetHeader("Content-Type", kBinaryPlistMime);
  (void)info.ToBinary(&resp.body);
  return resp;
}

AirPlayResponse AirPlaySession::HandlePairSetup(const AirPlayRequest& req) {
  if (callbacks_.on_state_changed) {
    callbacks_.on_state_changed(AirPlaySinkState::kPairing);
  }
  AirPlayResponse resp = MakeBaseResponse(req, 200, "OK");
  const status_t status =
      pairing_.HandlePairSetup(req.body.data(), req.body.size(), &resp.body);
  if (status != OK) {
    AVE_LOG(LS_ERROR) << "AirPlaySession pair-setup failed: " << status;
    return MakeBaseResponse(req, 400, "Bad Request");
  }
  resp.SetHeader("Content-Type", kOctetStreamMime);
  return resp;
}

AirPlayResponse AirPlaySession::HandlePairVerify(const AirPlayRequest& req) {
  if (callbacks_.on_state_changed) {
    callbacks_.on_state_changed(AirPlaySinkState::kPairing);
  }
  AirPlayResponse resp = MakeBaseResponse(req, 200, "OK");
  const status_t status =
      pairing_.HandlePairVerify(req.body.data(), req.body.size(), &resp.body);
  if (status != OK) {
    AVE_LOG(LS_ERROR) << "AirPlaySession pair-verify failed: " << status;
    return MakeBaseResponse(req, 401, "Unauthorized");
  }
  resp.SetHeader("Content-Type", kOctetStreamMime);
  return resp;
}

AirPlayResponse AirPlaySession::HandleFpSetup(const AirPlayRequest& req) {
  if (callbacks_.on_state_changed) {
    callbacks_.on_state_changed(AirPlaySinkState::kPairing);
  }
  AirPlayResponse resp = MakeBaseResponse(req, 200, "OK");
  const status_t status =
      pairing_.HandleFpSetup(req.body.data(), req.body.size(), &resp.body);
  if (status != OK) {
    AVE_LOG(LS_ERROR) << "AirPlaySession fp-setup failed: " << status;
    return MakeBaseResponse(req, 400, "Bad Request");
  }
  resp.SetHeader("Content-Type", kOctetStreamMime);
  return resp;
}

AirPlayResponse AirPlaySession::HandleOptions(const AirPlayRequest& req) {
  AirPlayResponse resp = MakeBaseResponse(req, 200, "OK");
  resp.SetHeader("Public",
                 "ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, OPTIONS, "
                 "GET_PARAMETER, SET_PARAMETER, POST, GET");
  return resp;
}

AirPlayResponse AirPlaySession::HandleSetup(const AirPlayRequest& req) {
  PlistValue req_plist;
  if (PlistValue::FromBinary(req.body.data(), req.body.size(), &req_plist) !=
          OK ||
      !req_plist.is_dict()) {
    AVE_LOG(LS_ERROR) << "AirPlaySession SETUP invalid binary plist";
    return MakeBaseResponse(req, 400, "Bad Request");
  }

  PlistValue res_plist = PlistValue::MakeDict();

  // Phase 1: Session keys (ekey + eiv), client metadata, and NTP timing.
  const PlistValue* ekey_val = req_plist.Find("ekey");
  const PlistValue* eiv_val = req_plist.Find("eiv");
  if (ekey_val != nullptr && ekey_val->is_data() && eiv_val != nullptr &&
      eiv_val->is_data()) {
    const auto& ekey = ekey_val->AsData();
    const auto& eiv = eiv_val->AsData();
    if (eiv.size() != kAes128KeySize || ekey.size() != kFairPlayEkeySize) {
      AVE_LOG(LS_ERROR) << "AirPlaySession SETUP invalid ekey/eiv sizes: "
                        << ekey.size() << "/" << eiv.size();
      return MakeBaseResponse(req, 400, "Bad Request");
    }

    Aes128Key fairplay_key{};
    if (pairing_.DecryptFairPlayKey(ekey.data(), ekey.size(), &fairplay_key) !=
        OK) {
      AVE_LOG(LS_ERROR) << "AirPlaySession SETUP FairPlay key decrypt failed";
      return MakeBaseResponse(req, 401, "Unauthorized");
    }

    std::memcpy(session_aes_iv_.data(), eiv.data(), kAes128KeySize);
    const std::string ua = req.GetHeader("User-Agent");
    const bool old_protocol = (ua.find("AirMyPC") != std::string::npos);
    if (!old_protocol && pairing_.has_ecdh_secret()) {
      session_aes_key_ =
          DeriveSessionAudioKey(fairplay_key, pairing_.ecdh_secret());
    } else {
      session_aes_key_ = fairplay_key;
    }
    session_keys_ready_ = true;

    if (const PlistValue* v = req_plist.Find("deviceID");
        v != nullptr && v->is_string()) {
      client_info_.device_id = v->AsString();
    }
    if (const PlistValue* v = req_plist.Find("name");
        v != nullptr && v->is_string()) {
      client_info_.name = v->AsString();
    }
    if (const PlistValue* v = req_plist.Find("model");
        v != nullptr && v->is_string()) {
      client_info_.model = v->AsString();
    }
    client_info_.user_agent = ua;

    uint16_t remote_timing_port = 0;
    if (const PlistValue* tp = req_plist.Find("timingPort"); tp != nullptr) {
      remote_timing_port = static_cast<uint16_t>(tp->AsUint(0));
    }
    bool use_ntp = true;
    if (const PlistValue* proto = req_plist.Find("timingProtocol");
        proto != nullptr && proto->is_string() && proto->AsString() == "None") {
      use_ntp = false;
    }

    StopTiming();
    auto timing_runner = std::make_unique<base::TaskRunner>(
        task_runner_factory_->CreateTaskRunner(
            "airplay_timing", base::TaskRunnerFactory::Priority::NORMAL));
    timing_ =
        std::make_unique<AirPlayTiming>(io_thread_, std::move(timing_runner));
    const base::net::SocketAddress timing_remote(
        remote_addr_.ipaddr(), use_ntp ? remote_timing_port : 0);
    if (timing_->Start(timing_remote, config_.timing_port) != OK) {
      AVE_LOG(LS_ERROR) << "AirPlaySession SETUP failed to start timing";
      StopTiming();
      return MakeBaseResponse(req, 500, "Internal Server Error");
    }

    res_plist.Set("timingPort", PlistValue::MakeUint(timing_->local_port()));
    res_plist.Set("eventPort", PlistValue::MakeUint(0));

    if (!client_notified_) {
      client_notified_ = true;
      if (callbacks_.on_client_connected) {
        callbacks_.on_client_connected(client_info_);
      }
    }
    if (callbacks_.on_state_changed) {
      callbacks_.on_state_changed(AirPlaySinkState::kNegotiating);
    }
  }

  // Phase 2: Stream setup (type=110 Mirror Video, type=96 RAOP Audio).
  const PlistValue* streams_val = req_plist.Find("streams");
  if (streams_val != nullptr && streams_val->is_array()) {
    if (!session_keys_ready_) {
      AVE_LOG(LS_ERROR) << "AirPlaySession SETUP streams before session keys";
      return MakeBaseResponse(req, 455, "Method Not Valid in This State");
    }

    PlistValue res_streams = PlistValue::MakeArray();
    for (const auto& stream_val : streams_val->AsArray()) {
      if (!stream_val.is_dict()) {
        continue;
      }
      const uint64_t type = stream_val.Find("type") != nullptr
                                ? stream_val.Find("type")->AsUint(0)
                                : 0;

      if (type == 110) {
        // Screen Mirroring TCP video stream.
        uint64_t stream_conn_id = 0;
        if (const PlistValue* sid = stream_val.Find("streamConnectionID");
            sid != nullptr) {
          stream_conn_id = sid->AsUint(0);
        }
        AVE_LOG(LS_INFO) << "AirPlaySession #" << conn_id_
                         << ": mirror video stream setup streamConnectionID="
                         << stream_conn_id;

        Aes128Key video_key{};
        Aes128Key video_iv{};
        DeriveMirrorStreamKeyAndIv(session_aes_key_, stream_conn_id, &video_key,
                                   &video_iv);

        StopVideo();
        auto rx_runner = std::make_unique<base::TaskRunner>(
            task_runner_factory_->CreateTaskRunner(
                "airplay_video_rx", base::TaskRunnerFactory::Priority::HIGH));

        AirPlayVideoReceiver::Callbacks vcbs;
        vcbs.on_codec_config = [this](const MirrorCodecConfig& cfg) {
          if (pipeline_ != nullptr) {
            pipeline_->OnVideoCodecConfig(cfg);
          }
          if (callbacks_.on_video_format_changed) {
            const char* mime = media::CodecIdToMime(cfg.codec_id);
            callbacks_.on_video_format_changed(cfg.width, cfg.height,
                                               mime != nullptr ? mime : "");
          }
        };
        vcbs.on_video_frame = [this](MirrorVideoFrame frame) {
          if (pipeline_ != nullptr) {
            const int64_t pts_us =
                timing_ != nullptr
                    ? timing_->ConvertRemoteNtpToLocalUs(
                          frame.ntp_timestamp_raw, /*is_mirror_video=*/true)
                    : static_cast<int64_t>(AirPlayTiming::NowMonotonicUs());
            pipeline_->OnVideoFrame(frame, pts_us);
          }
        };
        vcbs.on_video_paused = [this]() {
          if (pipeline_ != nullptr) {
            pipeline_->OnVideoPaused();
          }
          if (callbacks_.on_state_changed) {
            callbacks_.on_state_changed(AirPlaySinkState::kPaused);
          }
        };
        vcbs.on_video_resumed = [this]() {
          if (pipeline_ != nullptr) {
            pipeline_->OnVideoResumed();
          }
          if (callbacks_.on_state_changed) {
            callbacks_.on_state_changed(AirPlaySinkState::kStreaming);
          }
        };

        video_receiver_ = std::make_unique<AirPlayVideoReceiver>(
            io_thread_, std::move(rx_runner), video_key, video_iv,
            std::move(vcbs));
        if (video_receiver_->Start(config_.mirror_port) != OK) {
          AVE_LOG(LS_ERROR) << "AirPlaySession failed to start video receiver";
          video_receiver_.reset();
          return MakeBaseResponse(req, 500, "Internal Server Error");
        }

        PlistValue entry = PlistValue::MakeDict();
        entry.Set("type", PlistValue::MakeUint(110));
        entry.Set("dataPort",
                  PlistValue::MakeUint(video_receiver_->local_port()));
        res_streams.Append(std::move(entry));

        if (callbacks_.on_state_changed) {
          callbacks_.on_state_changed(AirPlaySinkState::kStreaming);
        }
      } else if (type == 96) {
        // RAOP UDP audio stream.
        AirPlayAudioConfig acfg;
        acfg.compression_type = static_cast<uint8_t>(
            stream_val.Find("ct") != nullptr ? stream_val.Find("ct")->AsUint(8)
                                             : 8);
        acfg.samples_per_frame =
            static_cast<uint32_t>(stream_val.Find("spf") != nullptr
                                      ? stream_val.Find("spf")->AsUint(0)
                                      : 0);
        acfg.sample_rate = 44100;
        acfg.channels = 2;
        acfg.aes_key = session_aes_key_;
        acfg.aes_iv = session_aes_iv_;
        acfg.encrypted = true;

        const uint16_t remote_control_port = static_cast<uint16_t>(
            stream_val.Find("controlPort") != nullptr
                ? stream_val.Find("controlPort")->AsUint(0)
                : 0);

        StopAudio();
        auto rx_runner = std::make_unique<base::TaskRunner>(
            task_runner_factory_->CreateTaskRunner(
                "airplay_audio_rx", base::TaskRunnerFactory::Priority::HIGH));

        AirPlayAudioReceiver::Callbacks acbs;
        acbs.on_format_changed = [this](const AirPlayAudioFormat& fmt) {
          if (pipeline_ != nullptr) {
            pipeline_->OnAudioFormatChanged(fmt);
          }
        };
        acbs.on_audio_frame = [this](AirPlayAudioFrame frame) {
          if (pipeline_ != nullptr) {
            pipeline_->OnAudioFrame(frame);
          }
        };

        audio_receiver_ = std::make_unique<AirPlayAudioReceiver>(
            io_thread_, std::move(rx_runner), acfg, timing_.get(),
            std::move(acbs));
        const base::net::SocketAddress remote_ctrl(remote_addr_.ipaddr(),
                                                   remote_control_port);
        if (audio_receiver_->Start(remote_ctrl, config_.audio_data_port,
                                   config_.audio_control_port) != OK) {
          AVE_LOG(LS_ERROR) << "AirPlaySession failed to start audio receiver";
          audio_receiver_.reset();
          return MakeBaseResponse(req, 500, "Internal Server Error");
        }

        PlistValue entry = PlistValue::MakeDict();
        entry.Set("type", PlistValue::MakeUint(96));
        entry.Set("dataPort",
                  PlistValue::MakeUint(audio_receiver_->data_port()));
        entry.Set("controlPort",
                  PlistValue::MakeUint(audio_receiver_->control_port()));
        res_streams.Append(std::move(entry));
      } else {
        AVE_LOG(LS_WARNING) << "AirPlaySession SETUP ignoring unknown stream "
                               "type="
                            << type;
      }
    }

    res_plist.Set("streams", std::move(res_streams));
  }

  AirPlayResponse resp = MakeBaseResponse(req, 200, "OK");
  resp.SetHeader("Content-Type", kBinaryPlistMime);
  (void)res_plist.ToBinary(&resp.body);
  return resp;
}

AirPlayResponse AirPlaySession::HandleRecord(const AirPlayRequest& req) {
  AirPlayResponse resp = MakeBaseResponse(req, 200, "OK");
  resp.SetHeader("Audio-Latency", "0");
  resp.SetHeader("Audio-Jack-Status", "connected; type=analog");
  return resp;
}

AirPlayResponse AirPlaySession::HandleGetParameter(const AirPlayRequest& req) {
  AirPlayResponse resp = MakeBaseResponse(req, 200, "OK");
  const std::string body_str(reinterpret_cast<const char*>(req.body.data()),
                             req.body.size());
  if (body_str.find("volume") != std::string::npos) {
    std::array<char, 64> buf{};
    std::snprintf(buf.data(), buf.size(), "volume: %.6f\r\n",
                  static_cast<double>(volume_db_));
    resp.SetHeader("Content-Type", "text/parameters");
    const size_t len = std::strlen(buf.data());
    resp.body.assign(reinterpret_cast<const uint8_t*>(buf.data()),
                     reinterpret_cast<const uint8_t*>(buf.data()) + len);
  }
  return resp;
}

AirPlayResponse AirPlaySession::HandleSetParameter(const AirPlayRequest& req) {
  const std::string content_type = req.GetHeader("Content-Type");
  if (content_type.find("text/parameters") != std::string::npos &&
      !req.body.empty()) {
    const std::string body_str(reinterpret_cast<const char*>(req.body.data()),
                               req.body.size());
    std::istringstream iss(body_str);
    std::string line;
    while (std::getline(iss, line)) {
      const size_t pos = line.find("volume:");
      if (pos != std::string::npos) {
        const char* start = line.c_str() + pos + 7;
        char* end = nullptr;
        const float vol = std::strtof(start, &end);
        if (end != start) {
          volume_db_ = vol;
          if (pipeline_ != nullptr) {
            pipeline_->SetVolumeDb(vol);
          }
          if (callbacks_.on_volume_changed) {
            callbacks_.on_volume_changed(vol);
          }
        }
      }
    }
  }
  return MakeBaseResponse(req, 200, "OK");
}

AirPlayResponse AirPlaySession::HandleFlush(const AirPlayRequest& req) {
  const int32_t seq = ParseFlushSeq(req.GetHeader("RTP-Info"));
  if (audio_receiver_) {
    audio_receiver_->Flush(seq);
  }
  if (pipeline_ != nullptr) {
    pipeline_->FlushAudio();
  }
  return MakeBaseResponse(req, 200, "OK");
}

AirPlayResponse AirPlaySession::HandleTeardown(const AirPlayRequest& req) {
  bool partial = false;
  if (!req.body.empty()) {
    PlistValue plist;
    if (PlistValue::FromBinary(req.body.data(), req.body.size(), &plist) ==
            OK &&
        plist.is_dict()) {
      const PlistValue* streams = plist.Find("streams");
      if (streams != nullptr && streams->is_array() &&
          !streams->AsArray().empty()) {
        partial = true;
        for (const auto& s : streams->AsArray()) {
          if (!s.is_dict()) {
            continue;
          }
          const uint64_t type =
              s.Find("type") != nullptr ? s.Find("type")->AsUint(0) : 0;
          if (type == 110) {
            StopVideo();
          } else if (type == 96) {
            StopAudio();
          }
        }
      }
    }
  }

  AirPlayResponse resp = MakeBaseResponse(req, 200, "OK");
  if (!partial) {
    Close();
    resp.close_connection = true;
  }
  return resp;
}

void AirPlaySession::StopVideo() {
  if (video_receiver_) {
    video_receiver_->Stop();
    video_receiver_.reset();
  }
}

void AirPlaySession::StopAudio() {
  if (audio_receiver_) {
    audio_receiver_->Stop();
    audio_receiver_.reset();
  }
}

void AirPlaySession::StopTiming() {
  if (timing_) {
    timing_->Stop();
    timing_.reset();
  }
}

}  // namespace airplay
}  // namespace cast
}  // namespace ave
