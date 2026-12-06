/*
 * plist_test.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/airplay/plist.h"

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "av_cast/airplay/airplay_capabilities.h"
#include "av_cast/airplay/airplay_config.h"
#include "av_cast/airplay/auth/airplay_crypto.h"
#include "test/gtest.h"

namespace ave {
namespace cast {
namespace airplay {
namespace {

TEST(PlistTest, RoundTripAllTypes) {
  PlistValue root = PlistValue::MakeDict();
  root.Set("bool_true", PlistValue::MakeBool(true));
  root.Set("bool_false", PlistValue::MakeBool(false));
  root.Set("small_uint", PlistValue::MakeUint(42));
  root.Set("large_uint", PlistValue::MakeUint(0x123456789ABCDEF0ULL));
  root.Set("neg_int", PlistValue::MakeInt(-123456));
  root.Set("real", PlistValue::MakeReal(12.345));
  root.Set("ascii", PlistValue::MakeString("AppleTV3,2"));
  root.Set("utf8", PlistValue::MakeString("客厅 AirPlay 电视"));
  root.Set("data", PlistValue::MakeData(std::vector<uint8_t>{
                       0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x11}));

  PlistValue arr = PlistValue::MakeArray();
  arr.Append(PlistValue::MakeUint(110));
  arr.Append(PlistValue::MakeString("stream"));
  PlistValue nested = PlistValue::MakeDict();
  nested.Set("width", PlistValue::MakeUint(1920));
  nested.Set("height", PlistValue::MakeUint(1080));
  arr.Append(std::move(nested));
  root.Set("streams", std::move(arr));

  std::vector<uint8_t> encoded;
  ASSERT_EQ(root.ToBinary(&encoded), OK);
  ASSERT_GE(encoded.size(), 40U);
  EXPECT_EQ(std::string(reinterpret_cast<const char*>(encoded.data()), 8),
            "bplist00");

  PlistValue decoded;
  ASSERT_EQ(PlistValue::FromBinary(encoded.data(), encoded.size(), &decoded),
            OK);
  ASSERT_TRUE(decoded.is_dict());

  EXPECT_TRUE(decoded.Find("bool_true")->AsBool());
  EXPECT_FALSE(decoded.Find("bool_false")->AsBool());
  EXPECT_EQ(decoded.Find("small_uint")->AsUint(0), 42ULL);
  EXPECT_EQ(decoded.Find("large_uint")->AsUint(0), 0x123456789ABCDEF0ULL);
  EXPECT_EQ(decoded.Find("neg_int")->AsInt(0), -123456LL);
  EXPECT_NEAR(decoded.Find("real")->AsReal(), 12.345, 1e-6);
  EXPECT_EQ(decoded.Find("ascii")->AsString(), "AppleTV3,2");
  EXPECT_EQ(decoded.Find("utf8")->AsString(), "客厅 AirPlay 电视");

  const auto* bin = decoded.Find("data");
  ASSERT_NE(bin, nullptr);
  ASSERT_TRUE(bin->is_data());
  EXPECT_EQ(bin->AsData(),
            (std::vector<uint8_t>{0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x11}));

  const auto* streams = decoded.Find("streams");
  ASSERT_NE(streams, nullptr);
  ASSERT_TRUE(streams->is_array());
  ASSERT_EQ(streams->AsArray().size(), 3U);
  EXPECT_EQ(streams->AsArray()[0].AsUint(0), 110ULL);
  EXPECT_EQ(streams->AsArray()[1].AsString(), "stream");
  EXPECT_EQ(streams->AsArray()[2].Find("width")->AsUint(0), 1920ULL);
}

TEST(PlistTest, RejectsMalformedInput) {
  PlistValue out;
  EXPECT_NE(PlistValue::FromBinary(nullptr, 0, &out), OK);

  const std::vector<uint8_t> short_buf = {'b', 'p', 'l', 'i', 's', 't'};
  EXPECT_NE(PlistValue::FromBinary(short_buf.data(), short_buf.size(), &out),
            OK);

  std::vector<uint8_t> bad_magic(64, 0);
  EXPECT_NE(PlistValue::FromBinary(bad_magic.data(), bad_magic.size(), &out),
            OK);
}

TEST(PlistTest, CapabilitiesInfoPlistRoundTrip) {
  AirPlayConfig cfg;
  cfg.device_name = "TestAirPlay";
  cfg.display_width = 1920;
  cfg.display_height = 1080;
  cfg.support_hevc = true;

  Ed25519KeyPair id;
  ASSERT_EQ(Ed25519KeyPair::Generate(&id), OK);
  const std::array<uint8_t, 6> mac = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
  AirPlayCapabilities caps(cfg, mac, id.PublicKey());

  EXPECT_EQ(caps.DeviceIdColon(), "02:11:22:33:44:55");
  EXPECT_EQ(caps.DeviceIdPlain(), "021122334455");
  EXPECT_EQ(caps.AirPlayServiceName(), "TestAirPlay");
  EXPECT_EQ(caps.RaopServiceName(), "021122334455@TestAirPlay");
  EXPECT_NE(caps.features_high() & (1U << (42 - 32)), 0U);

  const PlistValue info = caps.BuildInfoPlist(true, true, false, -5.0);
  std::vector<uint8_t> bin;
  ASSERT_EQ(info.ToBinary(&bin), OK);

  PlistValue decoded;
  ASSERT_EQ(PlistValue::FromBinary(bin.data(), bin.size(), &decoded), OK);
  ASSERT_TRUE(decoded.is_dict());
  EXPECT_EQ(decoded.Find("deviceID")->AsString(), "02:11:22:33:44:55");
  EXPECT_EQ(decoded.Find("model")->AsString(), "AppleTV3,2");
  ASSERT_NE(decoded.Find("displays"), nullptr);
  ASSERT_TRUE(decoded.Find("displays")->is_array());
  ASSERT_EQ(decoded.Find("displays")->AsArray().size(), 1U);
  EXPECT_EQ(
      decoded.Find("displays")->AsArray()[0].Find("widthPixels")->AsUint(0),
      1920ULL);
  ASSERT_NE(decoded.Find("txtAirPlay"), nullptr);
  ASSERT_NE(decoded.Find("txtRAOP"), nullptr);
}

TEST(PlistTest, EightByteIntWithHighBitSetReadsAsUint64) {
  // Apple macOS/iOS AirPlaySender encodes 64-bit random streamConnectionID
  // values with bit 63 set as 8-byte bplist00 integers (marker 0x13).
  constexpr uint64_t kHighBitStreamConnId = 13697396183937992248ULL;
  PlistValue root = PlistValue::MakeDict();
  root.Set("streamConnectionID",
           PlistValue::MakeInt(static_cast<int64_t>(kHighBitStreamConnId)));

  std::vector<uint8_t> encoded;
  ASSERT_EQ(root.ToBinary(&encoded), OK);

  PlistValue decoded;
  ASSERT_EQ(PlistValue::FromBinary(encoded.data(), encoded.size(), &decoded),
            OK);
  ASSERT_TRUE(decoded.is_dict());
  const PlistValue* sid = decoded.Find("streamConnectionID");
  ASSERT_NE(sid, nullptr);
  EXPECT_EQ(sid->AsUint(0), kHighBitStreamConnId);
}

}  // namespace
}  // namespace airplay
}  // namespace cast
}  // namespace ave
