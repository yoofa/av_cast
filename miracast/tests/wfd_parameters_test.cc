/*
 * wfd_parameters_test.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/miracast/wfd/wfd_parameters.h"

#include <gtest/gtest.h>

#include "av_cast/miracast/rtsp_message.h"
#include "av_cast/miracast/wfd/wfd_capabilities.h"

namespace ave {
namespace cast {
namespace miracast {
namespace {

TEST(WfdParametersTest, CapabilitiesFormatStandardM3Keys) {
  WfdCapabilities caps = WfdCapabilities::CreateDefaultSink(19000, 0);

  auto video = caps.FormatParameterValue("wfd_video_formats");
  ASSERT_TRUE(video.has_value());
  EXPECT_NE(video->find("38 00 "), std::string::npos);

  auto audio = caps.FormatParameterValue("wfd_audio_codecs");
  ASSERT_TRUE(audio.has_value());
  EXPECT_EQ(*audio, "LPCM 00000003 00, AAC 00000001 00");

  auto ports = caps.FormatParameterValue("wfd_client_rtp_ports");
  ASSERT_TRUE(ports.has_value());
  EXPECT_EQ(*ports, "RTP/AVP/UDP;unicast 19000 0 mode=play");

  EXPECT_EQ(caps.FormatParameterValue("wfd_content_protection"), "none");
  EXPECT_EQ(caps.FormatParameterValue("wfd_coupled_sink"), "00 none");
  EXPECT_EQ(caps.FormatParameterValue("wfd_standby_resume_capability"),
            "supported");
  EXPECT_FALSE(caps.FormatParameterValue("wfd_unknown_custom_key").has_value());
}

TEST(WfdParametersTest, ParseM3QueryNames) {
  const std::string body =
      "wfd_video_formats\r\n"
      "wfd_audio_codecs\r\n"
      "\r\n"
      "  wfd_client_rtp_ports  \n"
      "wfd_content_protection:\r\n";
  const auto names = ParseWfdParameterNames(body);
  ASSERT_EQ(names.size(), 4u);
  EXPECT_EQ(names[0], "wfd_video_formats");
  EXPECT_EQ(names[1], "wfd_audio_codecs");
  EXPECT_EQ(names[2], "wfd_client_rtp_ports");
  EXPECT_EQ(names[3], "wfd_content_protection");
}

TEST(WfdParametersTest, ParseM4AndM5SetParameters) {
  const std::string m4_body =
      "wfd_video_formats: 38 00 02 08 00000080 00000000 00000000 00 0000 0000 "
      "00 none none\r\n"
      "wfd_audio_codecs: AAC 00000001 00\r\n"
      "wfd_presentation_URL: rtsp://192.168.49.1/wfd1.0/streamid=0 none\r\n"
      "wfd_client_rtp_ports: RTP/AVP/UDP;unicast 19000 0 mode=play\r\n";

  WfdSessionParameters params;
  EXPECT_EQ(ParseWfdSetParameters(m4_body, &params), OK);

  ASSERT_TRUE(params.video.has_value());
  EXPECT_EQ(params.video->profile, 0x02);
  EXPECT_EQ(params.video->level, 0x08);
  EXPECT_EQ(params.video->mode.width, 1920);
  EXPECT_EQ(params.video->mode.height, 1080);
  EXPECT_EQ(params.video->mode.fps, 30);
  EXPECT_FALSE(params.video->mode.interlaced);

  ASSERT_TRUE(params.audio.has_value());
  EXPECT_EQ(params.audio->codec, WfdAudioCodec::kAac);
  EXPECT_EQ(params.audio->sample_rate, 48000);
  EXPECT_EQ(params.audio->channels, 2);

  EXPECT_EQ(params.presentation_url_0, "rtsp://192.168.49.1/wfd1.0/streamid=0");
  EXPECT_TRUE(params.presentation_url_1.empty());

  ASSERT_TRUE(params.client_rtp_ports.has_value());
  EXPECT_EQ(params.client_rtp_ports->rtp_port0, 19000);
  EXPECT_EQ(params.client_rtp_ports->rtp_port1, 0);
  EXPECT_FALSE(params.trigger_method.has_value());

  // Subsequent M5 preserves negotiated params while parsing trigger_method.
  const std::string m5_body = "wfd_trigger_method: SETUP\r\n";
  EXPECT_EQ(ParseWfdSetParameters(m5_body, &params), OK);
  ASSERT_TRUE(params.trigger_method.has_value());
  EXPECT_EQ(*params.trigger_method, WfdTriggerMethod::kSetup);
  EXPECT_EQ(params.presentation_url_0, "rtsp://192.168.49.1/wfd1.0/streamid=0");

  // Bare flags (M13 IDR / Standby).
  EXPECT_EQ(ParseWfdSetParameters("wfd_idr_request\r\n", &params), OK);
  EXPECT_TRUE(params.idr_request);
  EXPECT_FALSE(params.trigger_method.has_value());
}

TEST(WfdParametersTest, ParseTransportAndSessionHeaders) {
  WfdTransportInfo transport;
  EXPECT_TRUE(ParseRtspTransportHeader(
      "RTP/AVP/UDP;unicast;client_port=19000-19001;server_port=15550-15551;"
      "ssrc=DEADBEEF",
      &transport));
  EXPECT_EQ(transport.client_rtp_port, 19000);
  EXPECT_EQ(transport.client_rtcp_port, 19001);
  EXPECT_EQ(transport.server_rtp_port, 15550);
  EXPECT_EQ(transport.server_rtcp_port, 15551);
  EXPECT_EQ(transport.ssrc, "DEADBEEF");

  WfdSessionHeader sess;
  EXPECT_TRUE(ParseRtspSessionHeader("8A7B6C5D;timeout=45", &sess));
  EXPECT_EQ(sess.session_id, "8A7B6C5D");
  EXPECT_EQ(sess.timeout_seconds, 45);

  WfdSessionHeader sess_default;
  EXPECT_TRUE(ParseRtspSessionHeader("12345678", &sess_default));
  EXPECT_EQ(sess_default.session_id, "12345678");
  EXPECT_EQ(sess_default.timeout_seconds, 60);
}

TEST(RtspMessageTest, FramerHandlesFragmentedAndPipelinedMessages) {
  RtspMessage req = RtspMessage::MakeRequest("SET_PARAMETER", "*", 4);
  req.SetHeader("Content-Type", "text/parameters");
  req.body = "wfd_trigger_method: SETUP\r\n";

  RtspMessage resp = RtspMessage::MakeResponse(200, "OK", 1);
  resp.SetHeader("Public", "org.wfa.wfd1.0, SETUP, PLAY");

  const std::string combined = req.Serialize() + resp.Serialize();

  RtspMessageFramer framer;
  std::vector<RtspMessage> out;
  // Feed 1 byte at a time to stress incremental framing.
  for (char c : combined) {
    const uint8_t b = static_cast<uint8_t>(c);
    ASSERT_EQ(framer.Feed(&b, 1, &out), OK);
  }

  ASSERT_EQ(out.size(), 2u);
  EXPECT_TRUE(out[0].IsRequest());
  EXPECT_EQ(out[0].method, "SET_PARAMETER");
  EXPECT_EQ(out[0].GetCSeq(), 4);
  EXPECT_EQ(out[0].body, "wfd_trigger_method: SETUP\r\n");

  EXPECT_TRUE(out[1].IsResponse());
  EXPECT_EQ(out[1].status_code, 200);
  EXPECT_EQ(out[1].GetCSeq(), 1);
  EXPECT_EQ(out[1].GetHeader("public"), "org.wfa.wfd1.0, SETUP, PLAY");
  EXPECT_EQ(framer.buffered_bytes(), 0u);
}

}  // namespace
}  // namespace miracast
}  // namespace cast
}  // namespace ave
