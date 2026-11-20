/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "backend/sdm/SdmDisplayCapabilities.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <core/display_interface.h>
#include <core/sdm_types.h>
#include <sdm_display_intf_caps.h>
#include <sdm_display_intf_settings.h>
#include <utils/fence.h>

#include "bufferinfo/BufferInfo.h"
#include "compositor/DisplayInfo.h"

namespace android::drm_hwcomposer {
namespace {

using ::testing::_;
using ::testing::DoAll;
using ::testing::NiceMock;
using ::testing::NotNull;
using ::testing::Return;
using ::testing::SetArgPointee;

constexpr uint64_t kTestSdmDisplayId = 52;

class MockSdmCapsIntf : public sdm::SDMDisplayCapsIntf {
 public:
  MOCK_METHOD(sdm::DisplayError, GetHdrCapabilities,
              (uint64_t, uint32_t*, int32_t*, float*, float*, float*),
              (override));
  MOCK_METHOD(sdm::DisplayError, GetDisplayHwId, (uint64_t, int32_t*),
              (override));
  MOCK_METHOD(sdm::DisplayError, GetDisplayConnectionType,
              (uint64_t, sdm::DisplayClass*), (override));
};

class MockSdmSettingsIntf : public sdm::SDMDisplaySettingsIntf {
 public:
  MOCK_METHOD(sdm::DisplayError, SetIdleTimeout, (uint32_t), (override));
  MOCK_METHOD(sdm::DisplayError, GetColorModes, (uint64_t, uint32_t*, int32_t*),
              (override));
  MOCK_METHOD(sdm::DisplayError, GetAllDisplayAttributes,
              (uint64_t, (std::map<uint32_t, sdm::DisplayConfigVariableInfo>*)),
              (override));
  MOCK_METHOD(sdm::DisplayError, GetActiveConfig, (uint64_t, uint32_t*),
              (override));
  MOCK_METHOD(sdm::DisplayError, SetActiveConfig, (uint64_t, uint32_t),
              (override));
  MOCK_METHOD(sdm::DisplayError, SetColorModeWithRenderIntent,
              (uint64_t, int32_t, int32_t), (override));
  MOCK_METHOD(sdm::DisplayError, SetColorTransform,
              (uint64_t, const std::vector<float>&), (override));
  MOCK_METHOD(int, GetDisplayConfigGroup,
              (uint64_t, const sdm::DisplayConfigVariableInfo&), (override));
  MOCK_METHOD(sdm::DisplayError, SetDisplayBrightnessNits, (uint64_t, float),
              (override));
  MOCK_METHOD(sdm::DisplayError, GetReadbackBufferAttributes,
              (uint64_t, int32_t*, int32_t*), (override));
  MOCK_METHOD(sdm::DisplayError, GetReadbackBufferFence,
              (uint64_t, std::shared_ptr<sdm::Fence>*), (override));
  MOCK_METHOD(sdm::DisplayError, SetReadbackBuffer,
              (uint64_t, void*, const std::shared_ptr<sdm::Fence>&),
              (override));
  MOCK_METHOD(sdm::DisplayError, getDisplayDecorationSupport,
              (sdm::Display, uint32_t*, uint32_t*), (override));
};

struct SdmDisplayCapabilitiesTest : public ::testing::Test {
  void SetUp() override {
    ON_CALL(caps_intf, GetDisplayConnectionType(kTestSdmDisplayId, NotNull()))
        .WillByDefault(DoAll(SetArgPointee<1>(sdm::DISPLAY_CLASS_BUILTIN),
                             Return(sdm::kErrorNone)));
    ON_CALL(settings_intf, getDisplayDecorationSupport(kTestSdmDisplayId,
                                                       NotNull(), NotNull()))
        .WillByDefault(Return(sdm::kErrorNotSupported));
  }

  std::unique_ptr<SdmDisplayCapabilities> CreateCapabilities() {
    return std::make_unique<SdmDisplayCapabilities>(kTestSdmDisplayId,
                                                    /*state_manager=*/nullptr,
                                                    &caps_intf, &settings_intf);
  }

  NiceMock<MockSdmCapsIntf> caps_intf;
  NiceMock<MockSdmSettingsIntf> settings_intf;
};

TEST_F(SdmDisplayCapabilitiesTest, QueriesDisplayDecorationSupport) {
  EXPECT_CALL(settings_intf, getDisplayDecorationSupport(kTestSdmDisplayId,
                                                         NotNull(), NotNull()))
      .WillOnce(DoAll(SetArgPointee<1>(static_cast<uint32_t>(
                          sdm::SDMPixelFormat::PIXEL_FORMAT_R_8)),
                      SetArgPointee<2>(static_cast<uint32_t>(
                          sdm::SDMAlphaInterpretation::COVERAGE)),
                      Return(sdm::kErrorNone)));

  auto capabilities = CreateCapabilities();
  const auto support_opt = capabilities->GetDisplayDecorationSupport();
  ASSERT_TRUE(support_opt.has_value());
  const DisplayDecorationSupport support = support_opt.value_or(
      DisplayDecorationSupport{});
  EXPECT_EQ(support.format, BufferFormat::kR8);
  EXPECT_EQ(support.alpha_interpretation, AlphaInterpretation::kCoverage);
}

TEST_F(SdmDisplayCapabilitiesTest,
       DisplayDecorationReturnsNulloptWhenConnectionTypeQueryFails) {
  EXPECT_CALL(caps_intf, GetDisplayConnectionType(kTestSdmDisplayId, NotNull()))
      .WillOnce(Return(sdm::kErrorParameters));
  EXPECT_CALL(settings_intf, getDisplayDecorationSupport(_, _, _)).Times(0);

  auto capabilities = CreateCapabilities();
  EXPECT_FALSE(capabilities->GetDisplayDecorationSupport().has_value());
}

TEST_F(SdmDisplayCapabilitiesTest,
       DisplayDecorationReturnsNulloptWhenUnsupportedBySdm) {
  EXPECT_CALL(settings_intf, getDisplayDecorationSupport(kTestSdmDisplayId,
                                                         NotNull(), NotNull()))
      .WillOnce(Return(sdm::kErrorNotSupported));

  auto capabilities = CreateCapabilities();
  EXPECT_FALSE(capabilities->GetDisplayDecorationSupport().has_value());
}

TEST_F(SdmDisplayCapabilitiesTest,
       DisplayDecorationReturnsNulloptOnUnsupportedPixelFormat) {
  constexpr uint32_t kUnsupportedFormat = 0xdeadbeefU;
  EXPECT_CALL(settings_intf, getDisplayDecorationSupport(kTestSdmDisplayId,
                                                         NotNull(), NotNull()))
      .WillOnce(DoAll(SetArgPointee<1>(kUnsupportedFormat),
                      SetArgPointee<2>(static_cast<uint32_t>(
                          sdm::SDMAlphaInterpretation::MASK)),
                      Return(sdm::kErrorNone)));

  auto capabilities = CreateCapabilities();
  EXPECT_FALSE(capabilities->GetDisplayDecorationSupport().has_value());
}

TEST_F(SdmDisplayCapabilitiesTest, DisablesDecorationOnExternalDisplay) {
  ON_CALL(caps_intf, GetDisplayConnectionType(kTestSdmDisplayId, NotNull()))
      .WillByDefault(DoAll(SetArgPointee<1>(sdm::DISPLAY_CLASS_PLUGGABLE),
                           Return(sdm::kErrorNone)));
  ON_CALL(settings_intf,
          getDisplayDecorationSupport(kTestSdmDisplayId, NotNull(), NotNull()))
      .WillByDefault(DoAll(SetArgPointee<1>(static_cast<uint32_t>(
                               sdm::SDMPixelFormat::PIXEL_FORMAT_R_8)),
                           SetArgPointee<2>(static_cast<uint32_t>(
                               sdm::SDMAlphaInterpretation::COVERAGE)),
                           Return(sdm::kErrorNone)));

  EXPECT_CALL(settings_intf, getDisplayDecorationSupport(_, _, _)).Times(0);
  auto capabilities = CreateCapabilities();
  EXPECT_FALSE(capabilities->GetDisplayDecorationSupport().has_value());
}

}  // namespace
}  // namespace android::drm_hwcomposer
