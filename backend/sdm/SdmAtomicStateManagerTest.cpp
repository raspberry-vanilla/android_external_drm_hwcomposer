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

#include "backend/sdm/SdmAtomicStateManager.h"

#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <system/graphics-base-v1.0.h>

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <xf86drmMode.h>

#include <core/buffer_allocator.h>  // IWYU pragma: keep
#include <core/display_interface.h>
#include <core/sdm_types.h>
#include <core/socket_handler.h>              // IWYU pragma: keep
#include <sdm_compositor_cb_intf.h>           // IWYU pragma: keep
#include <sdm_compositor_sideband_cb_intf.h>  // IWYU pragma: keep
#include <sdm_display_intf_drawcycle.h>
#include <sdm_display_intf_lifecycle.h>
#include <sdm_display_intf_settings.h>
#include <utils/fence.h>

#include "backend/sdm/SnapAllocHandle.h"
#include "bufferinfo/BufferInfo.h"
#include "compositor/DisplayInfo.h"
#include "compositor/LayerData.h"
#include "compositor/LayerToPlaneJoiningPlan.h"
#include "drm/AtomicStateManager.h"
#include "drm/DrmMode.h"
#include "hwc/HwcDisplay.h"
#include "hwc/HwcWriteback.h"
#include "utils/fd.h"

namespace android::drm_hwcomposer {
namespace {

using ::testing::_;
using ::testing::DoAll;
using ::testing::InSequence;
using ::testing::NiceMock;
using ::testing::NotNull;
using ::testing::Return;
using ::testing::SetArgPointee;

constexpr uint64_t kTestSdmDisplayId = 52;
constexpr uint32_t kTestSdmConfigId = 1;
constexpr uint32_t kTestAltFpsSdmConfigId = 2;
constexpr uint32_t kTestAltResSdmConfigId = 3;
constexpr uint16_t kTestWidth = 1920;
constexpr uint16_t kTestHeight = 1080;
constexpr uint16_t kTestAltWidth = 2560;
constexpr uint16_t kTestAltHeight = 1440;
constexpr uint32_t kTestFps = 60;
constexpr uint32_t kTestAltFps = 120;
constexpr uint32_t kTestVsyncPeriodNs = 16666666;
constexpr uint32_t kTestAltVsyncPeriodNs = 8333333;
constexpr int kTestConfigGroupDefault = 0;
constexpr int kTestConfigGroupAltRes = 1;
constexpr uint16_t kTestHBlank = 160;
constexpr uint16_t kTestVBlank = 45;
constexpr uint32_t kTestKhzDivisor = 1000;
constexpr float kTestBrightnessNits = 250.0F;
constexpr float kTestBrightnessNitsAlt = 600.0F;
constexpr float kMatrixScaleA = 0.85F;
constexpr size_t kMatrixIndexB = 5;
constexpr float kMatrixScaleB = 0.65F;
constexpr float kMatrixScaleRetry = 0.75F;

class MockSdmLifeCycleIntf : public sdm::SDMDisplayLifeCycleIntf {
 public:
  MOCK_METHOD(sdm::DisplayError, Init,
              (sdm::BufferAllocator*, sdm::SocketHandler*,
               sdm::DebugCallbackIntf*),
              (override));
  MOCK_METHOD(void, RegisterCompositorCallback,
              (sdm::SDMCompositorCbIntf*, bool), (override));
  MOCK_METHOD(void, RegisterSideBandCallback,
              (sdm::SDMSideBandCompositorCbIntf*, bool), (override));
  MOCK_METHOD(sdm::DisplayError, SetPowerMode,
              (uint64_t disp_id, int32_t power_mode), (override));
};

class MockSdmDrawCycleIntf : public sdm::SDMDisplayDrawCycleIntf {
 public:
  MOCK_METHOD(sdm::DisplayError, SetActiveConfigIndex,
              (uint64_t disp_id, uint32_t index), (override));
  MOCK_METHOD(sdm::DisplayError, PresentDisplay,
              (uint64_t disp_id, std::shared_ptr<sdm::Fence>* out_retire_fence),
              (override));
  MOCK_METHOD(sdm::DisplayError, SetClientTarget,
              (uint64_t disp_id, const sdm::SnapHandle* target,
               std::shared_ptr<sdm::Fence> acquire_fence, int32_t dataspace,
               sdm::SDMRegion damage, uint32_t version),
              (override));
  MOCK_METHOD(sdm::DisplayError, WaitForDrawCycleToComplete, (uint64_t disp_id),
              (override));
  MOCK_METHOD(sdm::DisplayError, LayerStackUpdated, (uint64_t disp_id),
              (override));
  MOCK_METHOD(sdm::DisplayError, CommitOrPrepare,
              (uint64_t disp_id, bool validate_only,
               std::shared_ptr<sdm::Fence>* out_retire_fence,
               uint32_t* out_num_types, uint32_t* out_num_requests,
               bool* out_needs_commit),
              (override));
  MOCK_METHOD(sdm::DisplayError, AcceptDisplayChanges, (uint64_t disp_id),
              (override));
  MOCK_METHOD(sdm::DisplayError, GetChangedCompositionTypes,
              (uint64_t disp_id, uint32_t* out_num_elements,
               int64_t* out_layers, int32_t* out_types),
              (override));
  MOCK_METHOD(sdm::DisplayError, GetDisplayRequests,
              (uint64_t disp_id, int32_t* out_display_requests,
               uint32_t* out_num_elements, sdm::LayerId* out_layers,
               int32_t* out_layer_requests),
              (override));
};

class MockSdmSettingsIntf : public sdm::SDMDisplaySettingsIntf {
 public:
  MOCK_METHOD(sdm::DisplayError, SetIdleTimeout, (uint32_t timeout_ms),
              (override));
  MOCK_METHOD(sdm::DisplayError, GetColorModes,
              (uint64_t disp_id, uint32_t* out_num_modes, int32_t* out_modes),
              (override));
  MOCK_METHOD(
      sdm::DisplayError, GetAllDisplayAttributes,
      (uint64_t disp_id,
       (std::map<uint32_t, sdm::DisplayConfigVariableInfo>*)out_configs),
      (override));
  MOCK_METHOD(sdm::DisplayError, GetActiveConfig,
              (uint64_t disp_id, uint32_t* out_config_id), (override));
  MOCK_METHOD(sdm::DisplayError, SetActiveConfig,
              (uint64_t disp_id, uint32_t config_id), (override));
  MOCK_METHOD(sdm::DisplayError, SetColorModeWithRenderIntent,
              (uint64_t disp_id, int32_t color_mode, int32_t render_intent),
              (override));
  MOCK_METHOD(sdm::DisplayError, SetColorTransform,
              (uint64_t disp_id, const std::vector<float>& matrix), (override));
  MOCK_METHOD(int, GetDisplayConfigGroup,
              (uint64_t disp_id, const sdm::DisplayConfigVariableInfo& config),
              (override));
  MOCK_METHOD(sdm::DisplayError, SetDisplayBrightnessNits,
              (uint64_t disp_id, float brightness_nits), (override));
  MOCK_METHOD(sdm::DisplayError, GetReadbackBufferAttributes,
              (uint64_t disp_id, int32_t* format, int32_t* dataspace),
              (override));
  MOCK_METHOD(sdm::DisplayError, GetReadbackBufferFence,
              (uint64_t disp_id, std::shared_ptr<sdm::Fence>* release_fence),
              (override));
  MOCK_METHOD(sdm::DisplayError, SetReadbackBuffer,
              (uint64_t disp_id, void* buffer,
               const std::shared_ptr<sdm::Fence>& acquire_fence),
              (override));
  MOCK_METHOD(sdm::DisplayError, getDisplayDecorationSupport,
              (sdm::Display display, uint32_t* format, uint32_t* alpha),
              (override));
};

DrmMode MakeTestDrmMode(uint16_t width, uint16_t height, uint32_t vrefresh_hz) {
  drmModeModeInfo raw_mode{};
  raw_mode.hdisplay = width;
  raw_mode.vdisplay = height;
  raw_mode.vrefresh = vrefresh_hz;
  raw_mode.htotal = width + kTestHBlank;
  raw_mode.vtotal = height + kTestVBlank;
  raw_mode.clock = (raw_mode.htotal * raw_mode.vtotal * vrefresh_hz) /
                   kTestKhzDivisor;
  return DrmMode(&raw_mode);
}

struct SdmAtomicStateManagerTest : public ::testing::Test {
  void InitManagerWithNativeColorMode() {
    InitManagerWithColorModes({ColorMode::kNative});
  }

  void InitManagerWithColorModes(const std::vector<ColorMode>& modes) {
    supported_color_modes.clear();
    supported_color_modes.reserve(modes.size());
    for (ColorMode mode : modes) {
      supported_color_modes.push_back(static_cast<int32_t>(mode));
    }

    ON_CALL(settings_intf, GetColorModes(kTestSdmDisplayId, _, nullptr))
        .WillByDefault([this](uint64_t, uint32_t* out_num_modes, int32_t*) {
          *out_num_modes = static_cast<uint32_t>(supported_color_modes.size());
          return sdm::kErrorNone;
        });
    ON_CALL(settings_intf, GetColorModes(kTestSdmDisplayId, _, NotNull()))
        .WillByDefault([this](uint64_t, uint32_t* out_num_modes,
                              int32_t* out_modes) {
          *out_num_modes = static_cast<uint32_t>(supported_color_modes.size());
          std::copy(supported_color_modes.begin(), supported_color_modes.end(),
                    out_modes);
          return sdm::kErrorNone;
        });

    std::map<uint32_t, sdm::DisplayConfigVariableInfo> configs;
    sdm::DisplayConfigVariableInfo cfg{};
    cfg.x_pixels = kTestWidth;
    cfg.y_pixels = kTestHeight;
    cfg.fps = kTestFps;
    cfg.vsync_period_ns = kTestVsyncPeriodNs;
    configs[kTestSdmConfigId] = cfg;

    sdm::DisplayConfigVariableInfo alt_fps_cfg = cfg;
    alt_fps_cfg.fps = kTestAltFps;
    alt_fps_cfg.vsync_period_ns = kTestAltVsyncPeriodNs;
    configs[kTestAltFpsSdmConfigId] = alt_fps_cfg;

    sdm::DisplayConfigVariableInfo alt_res_cfg = cfg;
    alt_res_cfg.x_pixels = kTestAltWidth;
    alt_res_cfg.y_pixels = kTestAltHeight;
    configs[kTestAltResSdmConfigId] = alt_res_cfg;

    ON_CALL(settings_intf, GetDisplayConfigGroup(kTestSdmDisplayId, _))
        .WillByDefault([](uint64_t,
                          const sdm::DisplayConfigVariableInfo& config_info) {
          return config_info.x_pixels == kTestWidth ? kTestConfigGroupDefault
                                                    : kTestConfigGroupAltRes;
        });

    ON_CALL(settings_intf, GetAllDisplayAttributes(kTestSdmDisplayId, _))
        .WillByDefault(
            DoAll(SetArgPointee<1>(configs), Return(sdm::kErrorNone)));
    ON_CALL(settings_intf, GetActiveConfig(kTestSdmDisplayId, _))
        .WillByDefault(
            DoAll(SetArgPointee<1>(kTestSdmConfigId), Return(sdm::kErrorNone)));

    manager = std::make_unique<SdmAtomicStateManager>(kTestSdmDisplayId,
                                                      &lifecycle_intf,
                                                      &draw_cycle_intf,
                                                      &settings_intf);
  }

  void ExpectClientTargetDataspace(HwcColorspace colorspace,
                                   TransferFunction tf,
                                   BufferSampleRange sample_range,
                                   int32_t expected_dataspace) {
    InitManagerWithNativeColorMode();

    auto plan = std::make_shared<LayerToPlaneJoiningPlan>();
    LayerData client_layer{};
    client_layer.colorspace = colorspace;
    client_layer.transfer_func = tf;
    client_layer.bi = BufferInfo{};
    client_layer.bi->sample_range = sample_range;
    client_layer.bi->fds_shared = SnapAllocHandle::Create(nullptr);
    plan->plan.emplace_back(std::move(client_layer), nullptr, 0);
    plan->client_z_order = 0;

    AtomicCommitArgs args{};
    args.composition = plan;

    EXPECT_CALL(draw_cycle_intf, SetClientTarget(kTestSdmDisplayId, nullptr, _,
                                                 expected_dataspace, _, _))
        .Times(1)
        .WillOnce(Return(sdm::kErrorNone));
    EXPECT_CALL(draw_cycle_intf, PresentDisplay(kTestSdmDisplayId, _))
        .Times(1)
        .WillOnce(Return(sdm::kErrorNone));

    EXPECT_TRUE(manager->ExecuteAtomicCommit(args).has_value());
  }

  NiceMock<MockSdmLifeCycleIntf> lifecycle_intf;
  NiceMock<MockSdmDrawCycleIntf> draw_cycle_intf;
  NiceMock<MockSdmSettingsIntf> settings_intf;
  std::vector<int32_t> supported_color_modes;
  std::unique_ptr<SdmAtomicStateManager> manager;
};

// Verifies that an initial modeset commit (setting both display_mode and
// power_mode = kOn) that also carries a client-composited frame configures the
// SDM active config and power mode, uploads the client target, and presents the
// display in a single atomic commit.
TEST_F(SdmAtomicStateManagerTest,
       StagedPowerOnModesetFrameWithClientTargetCallsPresentDisplay) {
  InitManagerWithNativeColorMode();

  auto plan = std::make_shared<LayerToPlaneJoiningPlan>();
  LayerData client_layer{};
  client_layer.bi = BufferInfo{};
  client_layer.bi->fds_shared = SnapAllocHandle::Create(nullptr);
  plan->plan.emplace_back(std::move(client_layer), nullptr, 0);
  plan->client_z_order = 0;

  AtomicCommitArgs args{};
  args.display_mode = MakeTestDrmMode(kTestWidth, kTestHeight, kTestFps);
  args.power_mode = PowerMode::kOn;
  args.seamless = false;
  args.blocking = true;
  args.composition = plan;

  {
    InSequence seq;
    EXPECT_CALL(settings_intf,
                SetActiveConfig(kTestSdmDisplayId, kTestSdmConfigId))
        .Times(1)
        .WillOnce(Return(sdm::kErrorNone));
    EXPECT_CALL(lifecycle_intf,
                SetPowerMode(kTestSdmDisplayId,
                             static_cast<int32_t>(
                                 sdm::SDMPowerMode::POWER_MODE_ON)))
        .Times(1)
        .WillOnce(Return(sdm::kErrorNone));
    EXPECT_CALL(draw_cycle_intf,
                SetClientTarget(kTestSdmDisplayId, nullptr, _, _, _, _))
        .Times(1)
        .WillOnce(Return(sdm::kErrorNone));
    EXPECT_CALL(draw_cycle_intf, PresentDisplay(kTestSdmDisplayId, _))
        .Times(1)
        .WillOnce(Return(sdm::kErrorNone));
  }

  auto result = manager->ExecuteAtomicCommit(args);
  EXPECT_TRUE(result.has_value());
  EXPECT_TRUE(manager->IsActive());
}

// Verifies that on an already powered-on display, a steady-state frame commit
// with a client target updates the SDM client target and presents the
// composition without re-applying power or display mode settings.
TEST_F(SdmAtomicStateManagerTest,
       ActiveFrameWithClientTargetPresentsComposition) {
  InitManagerWithNativeColorMode();

  AtomicCommitArgs power_on_args{};
  power_on_args.power_mode = PowerMode::kOn;
  ON_CALL(lifecycle_intf, SetPowerMode(kTestSdmDisplayId, _))
      .WillByDefault(Return(sdm::kErrorNone));
  ASSERT_TRUE(manager->ExecuteAtomicCommit(power_on_args).has_value());

  auto plan = std::make_shared<LayerToPlaneJoiningPlan>();
  LayerData client_layer{};
  client_layer.bi = BufferInfo{};
  client_layer.bi->fds_shared = SnapAllocHandle::Create(nullptr);
  plan->plan.emplace_back(std::move(client_layer), nullptr, 0);
  plan->client_z_order = 0;

  AtomicCommitArgs frame_args{};
  frame_args.composition = plan;

  {
    InSequence seq;
    EXPECT_CALL(draw_cycle_intf,
                SetClientTarget(kTestSdmDisplayId, nullptr, _, _, _, _))
        .Times(1)
        .WillOnce(Return(sdm::kErrorNone));
    EXPECT_CALL(draw_cycle_intf, PresentDisplay(kTestSdmDisplayId, _))
        .Times(1)
        .WillOnce(Return(sdm::kErrorNone));
  }

  auto result = manager->ExecuteAtomicCommit(frame_args);
  EXPECT_TRUE(result.has_value());
}

// Verifies that if SDM rejects SetColorModeWithRenderIntent (e.g. with
// kErrorNotSupported), ExecuteAtomicCommit logs the error and continues
// presenting the frame rather than aborting the commit, and caches
// last_color_mode_ so the rejected mode is not retried on every frame.
TEST_F(SdmAtomicStateManagerTest,
       SetColorModeFailureDoesNotAbortCommitOrRetrySameMode) {
  InitManagerWithNativeColorMode();

  AtomicCommitArgs power_on_args{};
  power_on_args.power_mode = PowerMode::kOn;
  ON_CALL(lifecycle_intf, SetPowerMode(kTestSdmDisplayId, _))
      .WillByDefault(Return(sdm::kErrorNone));
  ASSERT_TRUE(manager->ExecuteAtomicCommit(power_on_args).has_value());

  auto plan = std::make_shared<LayerToPlaneJoiningPlan>();
  LayerData client_layer{};
  client_layer.bi = BufferInfo{};
  client_layer.bi->fds_shared = SnapAllocHandle::Create(nullptr);
  plan->plan.emplace_back(std::move(client_layer), nullptr, 0);
  plan->client_z_order = 0;

  AtomicCommitArgs args{};
  args.color_mode = ColorMode::kSrgb;
  args.composition = plan;

  {
    InSequence seq;
    EXPECT_CALL(settings_intf,
                SetColorModeWithRenderIntent(kTestSdmDisplayId,
                                             static_cast<int32_t>(
                                                 ColorMode::kSrgb),
                                             0))
        .Times(1)
        .WillOnce(Return(sdm::kErrorNotSupported));
    EXPECT_CALL(draw_cycle_intf,
                SetClientTarget(kTestSdmDisplayId, nullptr, _, _, _, _))
        .Times(1)
        .WillOnce(Return(sdm::kErrorNone));
    EXPECT_CALL(draw_cycle_intf, PresentDisplay(kTestSdmDisplayId, _))
        .Times(1)
        .WillOnce(Return(sdm::kErrorNone));
  }

  EXPECT_TRUE(manager->ExecuteAtomicCommit(args).has_value());

  EXPECT_CALL(settings_intf, SetColorModeWithRenderIntent(_, _, _)).Times(0);
  EXPECT_CALL(draw_cycle_intf,
              SetClientTarget(kTestSdmDisplayId, nullptr, _, _, _, _))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  EXPECT_CALL(draw_cycle_intf, PresentDisplay(kTestSdmDisplayId, _))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  EXPECT_TRUE(manager->ExecuteAtomicCommit(args).has_value());
}

TEST_F(SdmAtomicStateManagerTest,
       ClientTargetWithNullSnapAllocHandleFailsWithoutPresentDisplay) {
  InitManagerWithNativeColorMode();

  AtomicCommitArgs power_on_args{};
  power_on_args.power_mode = PowerMode::kOn;
  ON_CALL(lifecycle_intf, SetPowerMode(kTestSdmDisplayId, _))
      .WillByDefault(Return(sdm::kErrorNone));
  ASSERT_TRUE(manager->ExecuteAtomicCommit(power_on_args).has_value());

  auto plan = std::make_shared<LayerToPlaneJoiningPlan>();
  LayerData client_layer{};
  client_layer.bi = BufferInfo{};
  client_layer.bi->fds_shared = nullptr;
  plan->plan.emplace_back(std::move(client_layer), nullptr, 0);
  plan->client_z_order = 0;

  AtomicCommitArgs frame_args{};
  frame_args.composition = plan;

  EXPECT_CALL(draw_cycle_intf, SetClientTarget(_, _, _, _, _, _)).Times(0);
  EXPECT_CALL(draw_cycle_intf, PresentDisplay(_, _)).Times(0);

  EXPECT_FALSE(manager->ExecuteAtomicCommit(frame_args).has_value());
}

TEST_F(SdmAtomicStateManagerTest,
       BrightnessFailureDoesNotAbortFrameOrDropPresentFence) {
  InitManagerWithNativeColorMode();

  AtomicCommitArgs power_on_args{};
  power_on_args.power_mode = PowerMode::kOn;
  ON_CALL(lifecycle_intf, SetPowerMode(kTestSdmDisplayId, _))
      .WillByDefault(Return(sdm::kErrorNone));
  ASSERT_TRUE(manager->ExecuteAtomicCommit(power_on_args).has_value());

  auto plan = std::make_shared<LayerToPlaneJoiningPlan>();
  plan->plan.emplace_back(LayerData{}, nullptr, 0);

  AtomicCommitArgs frame_args{};
  frame_args.composition = plan;
  frame_args.brightness_nits = kTestBrightnessNits;

  {
    InSequence seq;
    EXPECT_CALL(settings_intf, SetDisplayBrightnessNits(kTestSdmDisplayId,
                                                        kTestBrightnessNits))
        .Times(1)
        .WillOnce(Return(sdm::kErrorNotSupported));
    EXPECT_CALL(draw_cycle_intf, PresentDisplay(kTestSdmDisplayId, _))
        .Times(1)
        .WillOnce(Return(sdm::kErrorNone));
  }

  auto result = manager->ExecuteAtomicCommit(frame_args);
  EXPECT_TRUE(result.has_value());
}

TEST_F(SdmAtomicStateManagerTest,
       ExecuteAtomicCommitCachesAndDeduplicatesBrightnessNits) {
  InitManagerWithNativeColorMode();

  AtomicCommitArgs power_on_args{};
  power_on_args.power_mode = PowerMode::kOn;
  ON_CALL(lifecycle_intf, SetPowerMode(kTestSdmDisplayId, _))
      .WillByDefault(Return(sdm::kErrorNone));
  ASSERT_TRUE(manager->ExecuteAtomicCommit(power_on_args).has_value());

  auto plan = std::make_shared<LayerToPlaneJoiningPlan>();
  plan->plan.emplace_back(LayerData{}, nullptr, 0);

  AtomicCommitArgs frame_args{};
  frame_args.composition = plan;
  frame_args.brightness_nits = kTestBrightnessNits;

  EXPECT_CALL(settings_intf,
              SetDisplayBrightnessNits(kTestSdmDisplayId, kTestBrightnessNits))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  EXPECT_CALL(draw_cycle_intf, PresentDisplay(kTestSdmDisplayId, _))
      .WillRepeatedly(Return(sdm::kErrorNone));

  ASSERT_TRUE(manager->ExecuteAtomicCommit(frame_args).has_value());

  ASSERT_TRUE(manager->ExecuteAtomicCommit(frame_args).has_value());

  frame_args.brightness_nits = kTestBrightnessNitsAlt;
  EXPECT_CALL(settings_intf, SetDisplayBrightnessNits(kTestSdmDisplayId,
                                                      kTestBrightnessNitsAlt))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  ASSERT_TRUE(manager->ExecuteAtomicCommit(frame_args).has_value());
}

TEST_F(SdmAtomicStateManagerTest,
       SeamlessRefreshRateSwitchOnActiveDisplayCallsSetActiveConfigIndex) {
  InitManagerWithNativeColorMode();

  AtomicCommitArgs power_on_args{};
  power_on_args.display_mode = MakeTestDrmMode(kTestWidth, kTestHeight,
                                               kTestFps);
  power_on_args.power_mode = PowerMode::kOn;
  ON_CALL(settings_intf, SetActiveConfig(kTestSdmDisplayId, kTestSdmConfigId))
      .WillByDefault(Return(sdm::kErrorNone));
  ON_CALL(lifecycle_intf, SetPowerMode(kTestSdmDisplayId, _))
      .WillByDefault(Return(sdm::kErrorNone));
  ASSERT_TRUE(manager->ExecuteAtomicCommit(power_on_args).has_value());

  AtomicCommitArgs mrr_args{};
  mrr_args.display_mode = MakeTestDrmMode(kTestWidth, kTestHeight, kTestAltFps);
  mrr_args.seamless = true;

  EXPECT_CALL(settings_intf, SetActiveConfig(_, _)).Times(0);
  EXPECT_CALL(draw_cycle_intf,
              SetActiveConfigIndex(kTestSdmDisplayId, kTestAltFpsSdmConfigId))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));

  EXPECT_TRUE(manager->ExecuteAtomicCommit(mrr_args).has_value());
}

TEST_F(SdmAtomicStateManagerTest,
       ResolutionChangeOnActiveDisplayCallsSetActiveConfig) {
  InitManagerWithNativeColorMode();

  AtomicCommitArgs power_on_args{};
  power_on_args.display_mode = MakeTestDrmMode(kTestWidth, kTestHeight,
                                               kTestFps);
  power_on_args.power_mode = PowerMode::kOn;
  ON_CALL(settings_intf, SetActiveConfig(kTestSdmDisplayId, kTestSdmConfigId))
      .WillByDefault(Return(sdm::kErrorNone));
  ON_CALL(lifecycle_intf, SetPowerMode(kTestSdmDisplayId, _))
      .WillByDefault(Return(sdm::kErrorNone));
  ASSERT_TRUE(manager->ExecuteAtomicCommit(power_on_args).has_value());

  AtomicCommitArgs modeset_args{};
  modeset_args.display_mode = MakeTestDrmMode(kTestAltWidth, kTestAltHeight,
                                              kTestFps);
  modeset_args.seamless = false;

  EXPECT_CALL(draw_cycle_intf, SetActiveConfigIndex(_, _)).Times(0);
  EXPECT_CALL(settings_intf,
              SetActiveConfig(kTestSdmDisplayId, kTestAltResSdmConfigId))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));

  EXPECT_TRUE(manager->ExecuteAtomicCommit(modeset_args).has_value());
}

TEST_F(SdmAtomicStateManagerTest,
       RedundantDisplayModeOnActiveDisplaySkipsSetActiveConfig) {
  InitManagerWithNativeColorMode();

  AtomicCommitArgs power_on_args{};
  power_on_args.display_mode = MakeTestDrmMode(kTestWidth, kTestHeight,
                                               kTestFps);
  power_on_args.power_mode = PowerMode::kOn;
  ON_CALL(settings_intf, SetActiveConfig(kTestSdmDisplayId, kTestSdmConfigId))
      .WillByDefault(Return(sdm::kErrorNone));
  ON_CALL(lifecycle_intf, SetPowerMode(kTestSdmDisplayId, _))
      .WillByDefault(Return(sdm::kErrorNone));
  ASSERT_TRUE(manager->ExecuteAtomicCommit(power_on_args).has_value());
  ASSERT_TRUE(manager->IsActive());

  auto plan = std::make_shared<LayerToPlaneJoiningPlan>();
  plan->plan.emplace_back(LayerData{}, nullptr, 0);

  AtomicCommitArgs frame_args{};
  frame_args.display_mode = MakeTestDrmMode(kTestWidth, kTestHeight, kTestFps);
  frame_args.composition = plan;

  EXPECT_CALL(settings_intf, SetActiveConfig(_, _)).Times(0);
  EXPECT_CALL(draw_cycle_intf, SetActiveConfigIndex(_, _)).Times(0);
  EXPECT_CALL(draw_cycle_intf, PresentDisplay(kTestSdmDisplayId, _))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));

  EXPECT_TRUE(manager->ExecuteAtomicCommit(frame_args).has_value());
}

TEST_F(SdmAtomicStateManagerTest,
       ExecuteAtomicCommitCachesColorModeAndColorMatrixAcrossCommits) {
  InitManagerWithNativeColorMode();

  auto matrix_a = std::make_shared<HalColorTransformMatrix>(kIdentityMatrix);
  (*matrix_a)[0] = kMatrixScaleA;
  const std::vector<float> expected_matrix_a(matrix_a->begin(),
                                             matrix_a->end());

  // Commit 1: initial color_mode and color_matrix are forwarded to SDM.
  EXPECT_CALL(settings_intf,
              SetColorModeWithRenderIntent(kTestSdmDisplayId,
                                           static_cast<int32_t>(
                                               ColorMode::kDisplayP3),
                                           0))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  EXPECT_CALL(settings_intf,
              SetColorTransform(kTestSdmDisplayId, expected_matrix_a))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));

  AtomicCommitArgs commit1{};
  commit1.color_mode = ColorMode::kDisplayP3;
  commit1.color_matrix = matrix_a;
  EXPECT_TRUE(manager->ExecuteAtomicCommit(commit1).has_value());

  // Intermediate steady-state pageflip with unset color args must preserve
  // cached color state without invoking SDM.
  EXPECT_CALL(settings_intf, SetColorModeWithRenderIntent(_, _, _)).Times(0);
  EXPECT_CALL(settings_intf, SetColorTransform(_, _)).Times(0);

  AtomicCommitArgs empty_commit{};
  EXPECT_TRUE(manager->ExecuteAtomicCommit(empty_commit).has_value());

  // Commit 2: identical color_mode and a distinct shared_ptr with identical
  // matrix contents must be skipped via value-comparison caching (b/555745603).
  auto matrix_a_copy = std::make_shared<HalColorTransformMatrix>(*matrix_a);
  AtomicCommitArgs commit2{};
  commit2.color_mode = ColorMode::kDisplayP3;
  commit2.color_matrix = matrix_a_copy;
  EXPECT_TRUE(manager->ExecuteAtomicCommit(commit2).has_value());

  // Commit 3: changed color_mode and changed color_matrix are forwarded to SDM.
  auto matrix_b = std::make_shared<HalColorTransformMatrix>(kIdentityMatrix);
  (*matrix_b)[kMatrixIndexB] = kMatrixScaleB;
  const std::vector<float> expected_matrix_b(matrix_b->begin(),
                                             matrix_b->end());

  EXPECT_CALL(settings_intf, SetColorModeWithRenderIntent(kTestSdmDisplayId,
                                                          static_cast<int32_t>(
                                                              ColorMode::kSrgb),
                                                          0))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  EXPECT_CALL(settings_intf,
              SetColorTransform(kTestSdmDisplayId, expected_matrix_b))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));

  AtomicCommitArgs commit3{};
  commit3.color_mode = ColorMode::kSrgb;
  commit3.color_matrix = matrix_b;
  EXPECT_TRUE(manager->ExecuteAtomicCommit(commit3).has_value());
}

TEST_F(SdmAtomicStateManagerTest,
       FailedSetColorTransformDoesNotUpdateCachedValue) {
  InitManagerWithNativeColorMode();

  AtomicCommitArgs power_on_args{};
  power_on_args.power_mode = PowerMode::kOn;
  ON_CALL(lifecycle_intf, SetPowerMode(kTestSdmDisplayId, _))
      .WillByDefault(Return(sdm::kErrorNone));
  ASSERT_TRUE(manager->ExecuteAtomicCommit(power_on_args).has_value());

  auto plan = std::make_shared<LayerToPlaneJoiningPlan>();
  LayerData client_layer{};
  client_layer.bi = BufferInfo{};
  client_layer.bi->fds_shared = SnapAllocHandle::Create(nullptr);
  plan->plan.emplace_back(std::move(client_layer), nullptr, 0);
  plan->client_z_order = 0;

  auto matrix = std::make_shared<HalColorTransformMatrix>(kIdentityMatrix);
  (*matrix)[0] = kMatrixScaleRetry;
  const std::vector<float> expected_matrix(matrix->begin(), matrix->end());

  AtomicCommitArgs args{};
  args.color_matrix = matrix;
  args.composition = plan;

  // First commit: SetColorTransform fails, aborting the commit before present.
  EXPECT_CALL(settings_intf,
              SetColorTransform(kTestSdmDisplayId, expected_matrix))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNotSupported));
  EXPECT_CALL(draw_cycle_intf, PresentDisplay(_, _)).Times(0);

  EXPECT_FALSE(manager->ExecuteAtomicCommit(args).has_value());

  // Second commit with the same args: cached last_color_matrix_ was not
  // updated, so SetColorTransform is retried. When it succeeds, PresentDisplay
  // proceeds.
  EXPECT_CALL(settings_intf,
              SetColorTransform(kTestSdmDisplayId, expected_matrix))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  EXPECT_CALL(draw_cycle_intf,
              SetClientTarget(kTestSdmDisplayId, nullptr, _, _, _, _))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  EXPECT_CALL(draw_cycle_intf, PresentDisplay(kTestSdmDisplayId, _))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));

  EXPECT_TRUE(manager->ExecuteAtomicCommit(args).has_value());
}

TEST_F(SdmAtomicStateManagerTest,
       ExecuteAtomicCommitWithWritebackRetrievesFenceAndConsumesBuffer) {
  InitManagerWithNativeColorMode();

  auto plan = std::make_shared<LayerToPlaneJoiningPlan>();
  plan->plan.emplace_back(LayerData{}, nullptr, 0);

  WritebackBuffer wb_buffer{
      .bi =
          BufferInfo{
              .width = kTestWidth,
              .height = kTestHeight,
              .fds_shared = SnapAllocHandle::Create(nullptr),
          },
      .fb = nullptr,
  };
  auto writeback = std::make_shared<HwcWriteback>(nullptr,
                                                  std::move(wb_buffer));

  auto sdm_fence = sdm::Fence::Create(DupFd(STDIN_FILENO), "readback_fence");

  EXPECT_CALL(draw_cycle_intf, PresentDisplay(kTestSdmDisplayId, _))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  EXPECT_CALL(settings_intf, GetReadbackBufferFence(kTestSdmDisplayId, _))
      .Times(1)
      .WillOnce(DoAll(SetArgPointee<1>(sdm_fence), Return(sdm::kErrorNone)));

  AtomicCommitArgs commit_args{};
  commit_args.composition = plan;
  commit_args.writeback = writeback;
  ASSERT_TRUE(manager->ExecuteAtomicCommit(commit_args).has_value());
  EXPECT_TRUE(writeback->IsBufferConsumed());

  SharedFd out_fence = writeback->TakeOutFence();
  ASSERT_NE(out_fence, nullptr);
  EXPECT_GE(*out_fence, 0);
}

TEST_F(SdmAtomicStateManagerTest,
       ExecuteAtomicCommitWithDisarmedWritebackSucceedsWithoutQueryingFence) {
  InitManagerWithNativeColorMode();

  auto plan = std::make_shared<LayerToPlaneJoiningPlan>();
  plan->plan.emplace_back(LayerData{}, nullptr, 0);

  WritebackBuffer wb_buffer{
      .bi =
          BufferInfo{
              .width = kTestWidth,
              .height = kTestHeight,
              .fds_shared = SnapAllocHandle::Create(nullptr),
          },
      .fb = nullptr,
  };
  auto writeback = std::make_shared<HwcWriteback>(nullptr,
                                                  std::move(wb_buffer));
  (void)writeback->ConsumeBuffer();

  EXPECT_CALL(draw_cycle_intf, PresentDisplay(kTestSdmDisplayId, _))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  EXPECT_CALL(settings_intf, GetReadbackBufferFence(_, _)).Times(0);

  AtomicCommitArgs commit_args{};
  commit_args.composition = plan;
  commit_args.writeback = writeback;
  EXPECT_TRUE(manager->ExecuteAtomicCommit(commit_args).has_value());
  EXPECT_EQ(writeback->TakeOutFence(), nullptr);
}

TEST_F(SdmAtomicStateManagerTest,
       UpdateClientTargetPassesReconstructedDataspace) {
  const int32_t expected_dataspace = static_cast<int32_t>(
                                         HAL_DATASPACE_STANDARD_BT709) |
                                     static_cast<int32_t>(
                                         HAL_DATASPACE_TRANSFER_SRGB) |
                                     static_cast<int32_t>(
                                         HAL_DATASPACE_RANGE_FULL);
  ExpectClientTargetDataspace(HwcColorspace::kBt709, TransferFunction::kSrgb,
                              BufferSampleRange::kFullRange,
                              expected_dataspace);
}

TEST_F(SdmAtomicStateManagerTest, UpdateClientTargetPassesHdrDataspace) {
  const int32_t expected_dataspace = static_cast<int32_t>(
                                         HAL_DATASPACE_STANDARD_BT2020) |
                                     static_cast<int32_t>(
                                         HAL_DATASPACE_TRANSFER_ST2084) |
                                     static_cast<int32_t>(
                                         HAL_DATASPACE_RANGE_FULL);
  ExpectClientTargetDataspace(HwcColorspace::kBt2020, TransferFunction::kPq,
                              BufferSampleRange::kFullRange,
                              expected_dataspace);
}

TEST_F(SdmAtomicStateManagerTest,
       UpdateClientTargetPassesUnknownDataspaceByDefault) {
  ExpectClientTargetDataspace(HwcColorspace::kDefault,
                              TransferFunction::kUnknown,
                              BufferSampleRange::kUndefined,
                              HAL_DATASPACE_UNKNOWN);
}

TEST_F(SdmAtomicStateManagerTest,
       Bt2020ColorspaceMapsSrgbToDisplayBt2020AndDeduplicates) {
  InitManagerWithColorModes(
      {ColorMode::kNative, ColorMode::kSrgb, ColorMode::kDisplayBt2020});

  EXPECT_CALL(settings_intf,
              SetColorModeWithRenderIntent(kTestSdmDisplayId,
                                           static_cast<int32_t>(
                                               ColorMode::kDisplayBt2020),
                                           0))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));

  AtomicCommitArgs srgb_args{};
  srgb_args.colorspace = HwcColorspace::kBt2020;
  srgb_args.color_mode = ColorMode::kSrgb;
  EXPECT_TRUE(manager->ExecuteAtomicCommit(srgb_args).has_value());

  AtomicCommitArgs bt2020_args{};
  bt2020_args.colorspace = HwcColorspace::kBt2020;
  bt2020_args.color_mode = ColorMode::kDisplayBt2020;
  EXPECT_TRUE(manager->ExecuteAtomicCommit(bt2020_args).has_value());
}

TEST_F(SdmAtomicStateManagerTest, Bt2020ColorspacePreservesNativeColorMode) {
  InitManagerWithColorModes(
      {ColorMode::kNative, ColorMode::kSrgb, ColorMode::kDisplayBt2020});

  EXPECT_CALL(settings_intf,
              SetColorModeWithRenderIntent(kTestSdmDisplayId,
                                           static_cast<int32_t>(
                                               ColorMode::kNative),
                                           0))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));

  AtomicCommitArgs args{};
  args.colorspace = HwcColorspace::kBt2020;
  args.color_mode = ColorMode::kNative;
  EXPECT_TRUE(manager->ExecuteAtomicCommit(args).has_value());
}

TEST_F(SdmAtomicStateManagerTest,
       Bt2020ColorspacePreservesExplicitHdrColorModes) {
  InitManagerWithColorModes({ColorMode::kNative, ColorMode::kSrgb,
                             ColorMode::kDisplayBt2020, ColorMode::kBt2020,
                             ColorMode::kBt2100Pq, ColorMode::kBt2100Hlg});

  {
    InSequence seq;
    EXPECT_CALL(settings_intf,
                SetColorModeWithRenderIntent(kTestSdmDisplayId,
                                             static_cast<int32_t>(
                                                 ColorMode::kBt2100Pq),
                                             0))
        .WillOnce(Return(sdm::kErrorNone));
    EXPECT_CALL(settings_intf,
                SetColorModeWithRenderIntent(kTestSdmDisplayId,
                                             static_cast<int32_t>(
                                                 ColorMode::kBt2100Hlg),
                                             0))
        .WillOnce(Return(sdm::kErrorNone));
    EXPECT_CALL(settings_intf,
                SetColorModeWithRenderIntent(kTestSdmDisplayId,
                                             static_cast<int32_t>(
                                                 ColorMode::kBt2020),
                                             0))
        .WillOnce(Return(sdm::kErrorNone));
  }

  AtomicCommitArgs pq_args{};
  pq_args.colorspace = HwcColorspace::kBt2020;
  pq_args.color_mode = ColorMode::kBt2100Pq;
  EXPECT_TRUE(manager->ExecuteAtomicCommit(pq_args).has_value());

  AtomicCommitArgs hlg_args{};
  hlg_args.colorspace = HwcColorspace::kBt2020;
  hlg_args.color_mode = ColorMode::kBt2100Hlg;
  EXPECT_TRUE(manager->ExecuteAtomicCommit(hlg_args).has_value());

  AtomicCommitArgs bt2020_args{};
  bt2020_args.colorspace = HwcColorspace::kBt2020;
  bt2020_args.color_mode = ColorMode::kBt2020;
  EXPECT_TRUE(manager->ExecuteAtomicCommit(bt2020_args).has_value());
}

TEST_F(SdmAtomicStateManagerTest, DefaultColorspacePreservesDisplayBt2020) {
  InitManagerWithColorModes(
      {ColorMode::kNative, ColorMode::kSrgb, ColorMode::kDisplayBt2020});

  EXPECT_CALL(settings_intf,
              SetColorModeWithRenderIntent(kTestSdmDisplayId,
                                           static_cast<int32_t>(
                                               ColorMode::kDisplayBt2020),
                                           0))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));

  AtomicCommitArgs args{};
  args.colorspace = HwcColorspace::kDefault;
  args.color_mode = ColorMode::kDisplayBt2020;
  EXPECT_TRUE(manager->ExecuteAtomicCommit(args).has_value());
}

TEST_F(SdmAtomicStateManagerTest,
       Bt2020ColorspaceKeepsSrgbWhenDisplayBt2020Unsupported) {
  InitManagerWithColorModes({ColorMode::kNative, ColorMode::kSrgb});

  EXPECT_CALL(settings_intf, SetColorModeWithRenderIntent(kTestSdmDisplayId,
                                                          static_cast<int32_t>(
                                                              ColorMode::kSrgb),
                                                          0))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));

  AtomicCommitArgs args{};
  args.colorspace = HwcColorspace::kBt2020;
  args.color_mode = ColorMode::kSrgb;
  EXPECT_TRUE(manager->ExecuteAtomicCommit(args).has_value());
}

TEST_F(SdmAtomicStateManagerTest,
       Bt2020ColorspaceWithoutColorModeSkipsSetColorMode) {
  InitManagerWithColorModes(
      {ColorMode::kNative, ColorMode::kSrgb, ColorMode::kDisplayBt2020});

  EXPECT_CALL(settings_intf, SetColorModeWithRenderIntent(_, _, _)).Times(0);

  AtomicCommitArgs args{};
  args.colorspace = HwcColorspace::kBt2020;
  EXPECT_TRUE(manager->ExecuteAtomicCommit(args).has_value());
}
}  // namespace
}  // namespace android::drm_hwcomposer
