/*
 * wfd_device_info_test.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/miracast/wfd/wfd_device_info.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

namespace ave {
namespace cast {
namespace miracast {
namespace {

TEST(WfdDeviceInfoTest, PrimarySinkDefaultSerialization) {
  WfdDeviceInfo info = WfdDeviceInfo::CreatePrimarySink();
  EXPECT_EQ(info.device_type, WfdDeviceType::kPrimarySink);
  EXPECT_TRUE(info.IsSink());
  EXPECT_FALSE(info.IsSource());
  EXPECT_TRUE(info.session_available);
  EXPECT_EQ(info.control_port, 7236);
  EXPECT_EQ(info.max_throughput_mbps, 50);

  // Standard WFD Primary Sink subelement:
  // id=0x00, len=0x0006, bitmap=0x0011, port=0x1c44 (7236), max_tp=0x0032 (50)
  const std::vector<uint8_t> expected = {0x00, 0x00, 0x06, 0x00, 0x11,
                                         0x1c, 0x44, 0x00, 0x32};
  const auto bytes = info.SerializeSubelements();
  EXPECT_EQ(bytes, expected);

  WfdDeviceInfo parsed;
  EXPECT_EQ(WfdDeviceInfo::ParseSubelements(bytes, &parsed), OK);
  EXPECT_EQ(parsed.device_type, WfdDeviceType::kPrimarySink);
  EXPECT_TRUE(parsed.session_available);
  EXPECT_FALSE(parsed.content_protection_supported);
  EXPECT_EQ(parsed.control_port, 7236);
  EXPECT_EQ(parsed.max_throughput_mbps, 50);
  EXPECT_FALSE(parsed.has_r2);
}

TEST(WfdDeviceInfoTest, ParseSourceWithR2AndFlags) {
  WfdDeviceInfo src;
  src.device_type = WfdDeviceType::kSource;
  src.session_available = true;
  src.content_protection_supported = true;
  src.coupled_sink_supported_by_source = true;
  src.control_port = 8554;
  src.max_throughput_mbps = 100;
  src.has_r2 = true;
  src.r2_device_info_bitmap = 0x0001;

  EXPECT_TRUE(src.IsSource());
  EXPECT_FALSE(src.IsSink());

  const auto bytes = src.SerializeSubelements();
  ASSERT_EQ(bytes.size(), 14u);

  WfdDeviceInfo parsed;
  EXPECT_EQ(WfdDeviceInfo::ParseSubelements(bytes, &parsed), OK);
  EXPECT_EQ(parsed.device_type, WfdDeviceType::kSource);
  EXPECT_TRUE(parsed.IsSource());
  EXPECT_TRUE(parsed.session_available);
  EXPECT_TRUE(parsed.content_protection_supported);
  EXPECT_TRUE(parsed.coupled_sink_supported_by_source);
  EXPECT_EQ(parsed.control_port, 8554);
  EXPECT_EQ(parsed.max_throughput_mbps, 100);
  EXPECT_TRUE(parsed.has_r2);
  EXPECT_EQ(parsed.r2_device_info_bitmap, 0x0001);
}

TEST(WfdDeviceInfoTest, ParseErrorsAndMissingDeviceInfo) {
  WfdDeviceInfo out;
  EXPECT_EQ(WfdDeviceInfo::ParseSubelements({}, &out), NAME_NOT_FOUND);
  EXPECT_EQ(WfdDeviceInfo::ParseSubelements({0x00, 0x00}, &out), BAD_VALUE);
  // Truncated payload (declared len=6, only 3 bytes follow).
  EXPECT_EQ(WfdDeviceInfo::ParseSubelements(
                {0x00, 0x00, 0x06, 0x00, 0x11, 0x1c}, &out),
            BAD_VALUE);
  // Wrong Device Info length (len=4 instead of 6).
  EXPECT_EQ(WfdDeviceInfo::ParseSubelements(
                {0x00, 0x00, 0x04, 0x00, 0x11, 0x1c, 0x44}, &out),
            BAD_VALUE);
  // Valid non-DeviceInfo subelement only -> NAME_NOT_FOUND.
  EXPECT_EQ(
      WfdDeviceInfo::ParseSubelements({0x09, 0x00, 0x02, 0x00, 0x01}, &out),
      NAME_NOT_FOUND);
}

}  // namespace
}  // namespace miracast
}  // namespace cast
}  // namespace ave
