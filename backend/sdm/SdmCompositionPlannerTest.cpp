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

#include "backend/sdm/SdmCompositionPlanner.h"

#include <unistd.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cutils/native_handle.h>
#include <drm/drm_fourcc.h>
#include <system/graphics-base-v1.0.h>

#include <SnapHandle.h>              // IWYU pragma: keep
#include <core/buffer_allocator.h>   // IWYU pragma: keep
#include <core/display_interface.h>  // IWYU pragma: keep
#include <core/layer_stack.h>
#include <core/sdm_types.h>
#include <sdm_display_intf_drawcycle.h>
#include <sdm_display_intf_layer_builder.h>
#include <sdm_display_intf_settings.h>
#include <utils/fence.h>

#include "backend/sdm/SnapAllocHandle.h"
#include "bufferinfo/BufferInfo.h"
#include "compositor/CompositionPlanner.h"
#include "compositor/CompositorTestUtils.h"
#include "compositor/DisplayInfo.h"
#include "compositor/LayerData.h"
#include "compositor/LayerToPlaneJoiningPlan.h"  // IWYU pragma: keep
#include "hwc/HwcLayer.h"
#include "hwc/HwcWriteback.h"
#include "utils/fd.h"

namespace android::drm_hwcomposer {
namespace {

using ::testing::_;
using ::testing::AllOf;
using ::testing::DoAll;
using ::testing::ElementsAreArray;
using ::testing::Field;
using ::testing::Invoke;
using ::testing::Matcher;
using ::testing::NiceMock;
using ::testing::NotNull;
using ::testing::Return;
using ::testing::ReturnRef;
using ::testing::SaveArg;
using ::testing::SetArgPointee;
using ::vendor::qti::hardware::display::snapalloc::SnapHandle;

Matcher<sdm::SDMRect> SdmRectEq(const IRect& expected) {
  return AllOf(Field("left", &sdm::SDMRect::left, expected.left),
               Field("top", &sdm::SDMRect::top, expected.top),
               Field("right", &sdm::SDMRect::right, expected.right),
               Field("bottom", &sdm::SDMRect::bottom, expected.bottom));
}

Matcher<sdm::SDMRegion> SdmRegionEq(const std::vector<IRect>& expected_rects) {
  std::vector<Matcher<sdm::SDMRect>> rect_matchers;
  rect_matchers.reserve(expected_rects.size());
  for (const auto& rect : expected_rects) {
    rect_matchers.push_back(SdmRectEq(rect));
  }
  return AllOf(Field("num_rects", &sdm::SDMRegion::num_rects,
                     expected_rects.size()),
               Field("rects", &sdm::SDMRegion::rects,
                     ElementsAreArray(rect_matchers)));
}

constexpr uint64_t kTestSdmDisplayId = 52;
constexpr int64_t kFirstSdmLayerId = 10;
constexpr int64_t kSecondSdmLayerId = 11;
constexpr int64_t kThirdSdmLayerId = 12;
constexpr uint32_t kSparseZOrderHigh = 100;
constexpr int32_t kTestLayerWidth = 1920;
constexpr int32_t kTestLayerHeight = 1080;
constexpr int32_t kSdmCompositionClient = 1;
constexpr int32_t kSdmCompositionDevice = 2;
constexpr int32_t kSdmCompositionDisplayDecoration = 6;
constexpr float kSolidRed = 0.5F;
constexpr float kSolidGreen = 0.25F;
constexpr float kSolidBlue = 0.75F;
constexpr float kSolidAlpha = 1.0F;
constexpr uint8_t kExpectedRed = 128U;
constexpr uint8_t kExpectedGreen = 64U;
constexpr uint8_t kExpectedBlue = 191U;
constexpr uint8_t kExpectedAlpha = 255U;
constexpr float kTestBrightness = 0.65F;

class MockSdmLayerBuilderIntf : public sdm::SDMDisplayLayerBuilderIntf {
 public:
  MOCK_METHOD(sdm::DisplayError, Init,
              (sdm::BufferAllocator * buffer_allocator, uint64_t disp_id),
              (override));
  MOCK_METHOD(sdm::DisplayError, CreateLayer,
              (uint64_t disp_id, int64_t* out_layer_id), (override));
  MOCK_METHOD(sdm::DisplayError, DestroyLayer,
              (uint64_t disp_id, int64_t layer_id), (override));
  MOCK_METHOD(sdm::DisplayError, SetLayerBuffer,
              (uint64_t disp_id, int64_t layer_id,
               vendor::qti::hardware::display::snapalloc::SnapHandle* buffer,
               std::shared_ptr<sdm::Fence> acquire_fence),
              (override));
  MOCK_METHOD(sdm::DisplayError, SetLayerBlendMode,
              (uint64_t disp_id, int64_t layer_id,
               sdm::LayerBlending blend_mode),
              (override));
  MOCK_METHOD(sdm::DisplayError, SetLayerDisplayFrame,
              (uint64_t disp_id, int64_t layer_id, sdm::SDMRect frame),
              (override));
  MOCK_METHOD(sdm::DisplayError, SetLayerColor,
              (uint64_t disp_id, int64_t layer_id, sdm::SDMColor color),
              (override));
  MOCK_METHOD(sdm::DisplayError, SetLayerPlaneAlpha,
              (uint64_t disp_id, int64_t layer_id, float alpha), (override));
  MOCK_METHOD(sdm::DisplayError, SetLayerSourceCrop,
              (uint64_t disp_id, int64_t layer_id, sdm::SDMRect crop),
              (override));
  MOCK_METHOD(sdm::DisplayError, SetLayerTransform,
              (uint64_t disp_id, int64_t layer_id, sdm::SDMTransform transform),
              (override));
  MOCK_METHOD(sdm::DisplayError, SetLayerZOrder,
              (uint64_t disp_id, int64_t layer_id, uint32_t z_order),
              (override));
  MOCK_METHOD(sdm::DisplayError, SetLayerSurfaceDamage,
              (uint64_t disp_id, int64_t layer_id, sdm::SDMRegion damage),
              (override));
  MOCK_METHOD(sdm::DisplayError, SetLayerCompositionType,
              (uint64_t disp_id, int64_t layer_id, int32_t type), (override));
  MOCK_METHOD(sdm::DisplayError, SetLayerDataspace,
              (uint64_t disp_id, int64_t layer_id, int32_t dataspace),
              (override));
  MOCK_METHOD(sdm::DisplayError, SetLayerBrightness,
              (uint64_t disp_id, int64_t layer_id, float brightness),
              (override));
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

struct SdmCompositionPlannerTest : public ::testing::Test {
  void SetUp() override {
    ON_CALL(display, CtmByGpu()).WillByDefault(Return(false));
    ON_CALL(display, GetClientLayer()).WillByDefault(ReturnRef(client_layer));
    ON_CALL(display, GetWriteback()).WillByDefault(Return(nullptr));
    ON_CALL(layer_intf, CreateLayer(kTestSdmDisplayId, NotNull()))
        .WillByDefault(Invoke([this](uint64_t /*disp_id*/, int64_t* out_id) {
          *out_id = next_sdm_layer_id++;
          return sdm::kErrorNone;
        }));
    ON_CALL(layer_intf, DestroyLayer(kTestSdmDisplayId, _))
        .WillByDefault(Return(sdm::kErrorNone));
    ON_CALL(draw_cycle_intf, CommitOrPrepare(kTestSdmDisplayId, _, _, _, _, _))
        .WillByDefault(Return(sdm::kErrorNeedsCommit));
    ON_CALL(draw_cycle_intf, AcceptDisplayChanges(kTestSdmDisplayId))
        .WillByDefault(Return(sdm::kErrorNone));
    ON_CALL(draw_cycle_intf,
            GetChangedCompositionTypes(kTestSdmDisplayId, NotNull(), _, _))
        .WillByDefault(DoAll(SetArgPointee<1>(0U), Return(sdm::kErrorNone)));
    ON_CALL(draw_cycle_intf,
            GetDisplayRequests(kTestSdmDisplayId, NotNull(), NotNull(), _, _))
        .WillByDefault(DoAll(SetArgPointee<1>(0), SetArgPointee<2>(0U),
                             Return(sdm::kErrorNone)));
    ON_CALL(settings_intf, SetReadbackBuffer(kTestSdmDisplayId, _, _))
        .WillByDefault(Return(sdm::kErrorNone));

    planner = std::make_unique<SdmCompositionPlanner>(kTestSdmDisplayId,
                                                      &layer_intf,
                                                      &draw_cycle_intf,
                                                      &settings_intf);
  }

  static std::shared_ptr<HwcWriteback> CreateWriteback(
      SnapHandle* snap_handle, SharedFd fence = nullptr,
      std::weak_ptr<PrimeFdsSharedBase>* out_weak_handle = nullptr) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    const auto* raw_handle = reinterpret_cast<buffer_handle_t>(snap_handle);
    auto fds_shared = SnapAllocHandle::Create(raw_handle);
    if (out_weak_handle != nullptr) {
      *out_weak_handle = fds_shared;
    }
    WritebackBuffer buffer{
        .bi =
            BufferInfo{
                .width = kTestLayerWidth,
                .height = kTestLayerHeight,
                .format = DRM_FORMAT_ABGR8888,
                .fds_shared = std::move(fds_shared),
            },
        .fb = nullptr,
        .fence = std::move(fence),
    };
    return std::make_shared<HwcWriteback>(nullptr, std::move(buffer));
  }

  NiceMock<MockCompositorDisplay> display;
  NiceMock<MockSdmLayerBuilderIntf> layer_intf;
  NiceMock<MockSdmDrawCycleIntf> draw_cycle_intf;
  NiceMock<MockSdmSettingsIntf> settings_intf;
  HwcLayer client_layer{nullptr};
  int64_t next_sdm_layer_id = kFirstSdmLayerId;
  std::unique_ptr<SdmCompositionPlanner> planner;
};

TEST_F(SdmCompositionPlannerTest,
       ValidateDeviceLayerCreatesSdmLayerAndBuildsDevicePlan) {
  const IRect full_frame{0, 0, kTestLayerWidth, kTestLayerHeight};
  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&display, full_frame, 0,
                                                     CompositionType::kDevice);
  std::vector<const HwcLayer*> layers = {&layer1};
  ON_CALL(display, GetOrderLayersByZPos()).WillByDefault(Return(layers));

  EXPECT_CALL(layer_intf, CreateLayer(kTestSdmDisplayId, NotNull())).Times(1);
  EXPECT_CALL(layer_intf,
              SetLayerCompositionType(kTestSdmDisplayId, kFirstSdmLayerId,
                                      kSdmCompositionDevice))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  EXPECT_CALL(draw_cycle_intf, LayerStackUpdated(kTestSdmDisplayId))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  EXPECT_CALL(draw_cycle_intf,
              CommitOrPrepare(kTestSdmDisplayId, true, _, _, _, _))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNeedsCommit));
  EXPECT_CALL(draw_cycle_intf, AcceptDisplayChanges(kTestSdmDisplayId))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));

  auto result = planner->ValidateDisplay(&display);
  EXPECT_FALSE(result.short_circuited);
  EXPECT_EQ(result.composition.flatten_reason,
            CompositionPlanner::FlattenReason::kNone);
  ASSERT_EQ(result.composition.composition_types.size(), 1U);
  EXPECT_EQ(result.composition.composition_types[&layer1],
            CompositionType::kDevice);
  ASSERT_NE(result.composition.composition_plan, nullptr);
  EXPECT_EQ(result.composition.composition_plan->plan.size(), 1U);
  EXPECT_FALSE(result.composition.composition_plan->client_z_order.has_value());
}

TEST_F(SdmCompositionPlannerTest,
       ValidateAppliesChangedCompositionTypesFromSdm) {
  const IRect full_frame{0, 0, kTestLayerWidth, kTestLayerHeight};
  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&display, full_frame, 0,
                                                     CompositionType::kDevice);
  std::vector<const HwcLayer*> layers = {&layer1};
  ON_CALL(display, GetOrderLayersByZPos()).WillByDefault(Return(layers));

  EXPECT_CALL(draw_cycle_intf,
              GetChangedCompositionTypes(kTestSdmDisplayId, NotNull(), nullptr,
                                         nullptr))
      .WillOnce(DoAll(SetArgPointee<1>(1U), Return(sdm::kErrorNone)));
  EXPECT_CALL(draw_cycle_intf,
              GetChangedCompositionTypes(kTestSdmDisplayId, NotNull(),
                                         NotNull(), NotNull()))
      .WillOnce(DoAll(SetArgPointee<1>(1U), SetArgPointee<2>(kFirstSdmLayerId),
                      SetArgPointee<3>(kSdmCompositionClient),
                      Return(sdm::kErrorNone)));

  auto result = planner->ValidateDisplay(&display);
  ASSERT_EQ(result.composition.composition_types.size(), 1U);
  EXPECT_EQ(result.composition.composition_types[&layer1],
            CompositionType::kClient);
  ASSERT_NE(result.composition.composition_plan, nullptr);
  ASSERT_TRUE(result.composition.composition_plan->client_z_order.has_value());
  EXPECT_EQ(result.composition.composition_plan->client_z_order.value_or(-1),
            0);
}

TEST_F(SdmCompositionPlannerTest,
       ValidateAssignsDenseSequentialZOrderForDuplicateOrSparseLayerZPos) {
  const IRect full_frame{0, 0, kTestLayerWidth, kTestLayerHeight};
  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&display, full_frame, 0,
                                                     CompositionType::kDevice);
  HwcLayer layer2 = CompositorTestUtils::CreateLayer(&display, full_frame, 0,
                                                     CompositionType::kDevice);
  HwcLayer layer3 = CompositorTestUtils::CreateLayer(&display, full_frame,
                                                     kSparseZOrderHigh,
                                                     CompositionType::kDevice);
  std::vector<const HwcLayer*> layers = {&layer1, &layer2, &layer3};
  ON_CALL(display, GetOrderLayersByZPos()).WillByDefault(Return(layers));

  EXPECT_CALL(layer_intf,
              SetLayerZOrder(kTestSdmDisplayId, kFirstSdmLayerId, 0U))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  EXPECT_CALL(layer_intf,
              SetLayerZOrder(kTestSdmDisplayId, kSecondSdmLayerId, 1U))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  EXPECT_CALL(layer_intf,
              SetLayerZOrder(kTestSdmDisplayId, kThirdSdmLayerId, 2U))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));

  auto result = planner->ValidateDisplay(&display);
  EXPECT_EQ(result.composition.flatten_reason,
            CompositionPlanner::FlattenReason::kNone);
}

TEST_F(SdmCompositionPlannerTest,
       ValidateFallsBackToClientCompositionWhenCommitOrPrepareFails) {
  const IRect full_frame{0, 0, kTestLayerWidth, kTestLayerHeight};
  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&display, full_frame, 0,
                                                     CompositionType::kDevice);
  HwcLayer layer2 = CompositorTestUtils::CreateLayer(&display, full_frame, 1,
                                                     CompositionType::kDevice);
  std::vector<const HwcLayer*> layers = {&layer1, &layer2};
  ON_CALL(display, GetOrderLayersByZPos()).WillByDefault(Return(layers));

  EXPECT_CALL(layer_intf,
              SetLayerCompositionType(kTestSdmDisplayId, kFirstSdmLayerId,
                                      kSdmCompositionDevice))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  EXPECT_CALL(layer_intf,
              SetLayerCompositionType(kTestSdmDisplayId, kSecondSdmLayerId,
                                      kSdmCompositionDevice))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  EXPECT_CALL(layer_intf,
              SetLayerCompositionType(kTestSdmDisplayId, kFirstSdmLayerId,
                                      kSdmCompositionClient))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  EXPECT_CALL(layer_intf,
              SetLayerCompositionType(kTestSdmDisplayId, kSecondSdmLayerId,
                                      kSdmCompositionClient))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));

  EXPECT_CALL(draw_cycle_intf, LayerStackUpdated(kTestSdmDisplayId))
      .Times(2)
      .WillRepeatedly(Return(sdm::kErrorNone));
  EXPECT_CALL(draw_cycle_intf,
              CommitOrPrepare(kTestSdmDisplayId, true, _, _, _, _))
      .Times(2)
      .WillOnce(Return(sdm::kErrorNotSupported))
      .WillOnce(Return(sdm::kErrorNeedsCommit));
  EXPECT_CALL(draw_cycle_intf, AcceptDisplayChanges(kTestSdmDisplayId))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));

  auto result = planner->ValidateDisplay(&display);
  EXPECT_EQ(result.composition.flatten_reason,
            CompositionPlanner::FlattenReason::kValidateFailed);
  ASSERT_EQ(result.composition.composition_types.size(), 2U);
  EXPECT_EQ(result.composition.composition_types[&layer1],
            CompositionType::kClient);
  EXPECT_EQ(result.composition.composition_types[&layer2],
            CompositionType::kClient);
  ASSERT_NE(result.composition.composition_plan, nullptr);
  EXPECT_EQ(result.composition.composition_plan->plan.size(), 1U);
  ASSERT_TRUE(result.composition.composition_plan->client_z_order.has_value());
  EXPECT_EQ(result.composition.composition_plan->client_z_order.value_or(-1),
            0);
}

TEST_F(SdmCompositionPlannerTest,
       ValidateSkipsEmptyChangedTypesAndDisplayRequestBufferQueries) {
  const IRect full_frame{0, 0, kTestLayerWidth, kTestLayerHeight};
  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&display, full_frame, 0,
                                                     CompositionType::kDevice);
  HwcLayer layer2 = CompositorTestUtils::CreateLayer(&display, full_frame, 1,
                                                     CompositionType::kDevice);
  std::vector<const HwcLayer*> layers = {&layer1, &layer2};
  ON_CALL(display, GetOrderLayersByZPos()).WillByDefault(Return(layers));

  EXPECT_CALL(draw_cycle_intf,
              GetChangedCompositionTypes(kTestSdmDisplayId, NotNull(), nullptr,
                                         nullptr))
      .Times(1)
      .WillOnce(DoAll(SetArgPointee<1>(0U), Return(sdm::kErrorNone)));
  EXPECT_CALL(draw_cycle_intf, GetDisplayRequests(kTestSdmDisplayId, NotNull(),
                                                  NotNull(), nullptr, nullptr))
      .Times(1)
      .WillOnce(DoAll(SetArgPointee<1>(0), SetArgPointee<2>(0U),
                      Return(sdm::kErrorNone)));

  auto result = planner->ValidateDisplay(&display);
  EXPECT_EQ(result.composition.flatten_reason,
            CompositionPlanner::FlattenReason::kNone);
  EXPECT_TRUE(result.composition.punch_out_layers.empty());
}

TEST_F(SdmCompositionPlannerTest,
       ValidateHandlesPartialCompositionTypeChangesAndDisplayRequests) {
  const IRect full_frame{0, 0, kTestLayerWidth, kTestLayerHeight};
  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&display, full_frame, 0,
                                                     CompositionType::kDevice);
  HwcLayer layer2 = CompositorTestUtils::CreateLayer(&display, full_frame, 1,
                                                     CompositionType::kDevice);
  std::vector<const HwcLayer*> layers = {&layer1, &layer2};
  ON_CALL(display, GetOrderLayersByZPos()).WillByDefault(Return(layers));

  // Only 1 of the 2 layers changes composition type to kClient, and only 1 of
  // the 2 layers requests ClearClientTarget punch-out.
  EXPECT_CALL(draw_cycle_intf,
              GetChangedCompositionTypes(kTestSdmDisplayId, NotNull(), nullptr,
                                         nullptr))
      .Times(1)
      .WillOnce(DoAll(SetArgPointee<1>(1U), Return(sdm::kErrorNone)));
  EXPECT_CALL(draw_cycle_intf,
              GetChangedCompositionTypes(kTestSdmDisplayId, NotNull(),
                                         NotNull(), NotNull()))
      .Times(1)
      .WillOnce(DoAll(SetArgPointee<1>(1U), SetArgPointee<2>(kSecondSdmLayerId),
                      SetArgPointee<3>(kSdmCompositionClient),
                      Return(sdm::kErrorNone)));

  constexpr auto kClearClientTargetMask = static_cast<int32_t>(
      sdm::SDMLayerRequest::ClearClientTarget);
  EXPECT_CALL(draw_cycle_intf, GetDisplayRequests(kTestSdmDisplayId, NotNull(),
                                                  NotNull(), nullptr, nullptr))
      .Times(1)
      .WillOnce(DoAll(SetArgPointee<1>(0), SetArgPointee<2>(1U),
                      Return(sdm::kErrorNone)));
  EXPECT_CALL(draw_cycle_intf,
              GetDisplayRequests(kTestSdmDisplayId, NotNull(), NotNull(),
                                 NotNull(), NotNull()))
      .Times(1)
      .WillOnce(DoAll(SetArgPointee<1>(0), SetArgPointee<2>(1U),
                      SetArgPointee<3>(kFirstSdmLayerId),
                      SetArgPointee<4>(kClearClientTargetMask),
                      Return(sdm::kErrorNone)));

  auto result = planner->ValidateDisplay(&display);
  ASSERT_EQ(result.composition.composition_types.size(), 2U);
  EXPECT_EQ(result.composition.composition_types[&layer1],
            CompositionType::kDevice);
  EXPECT_EQ(result.composition.composition_types[&layer2],
            CompositionType::kClient);
  ASSERT_EQ(result.composition.punch_out_layers.size(), 1U);
  EXPECT_EQ(result.composition.punch_out_layers[0], &layer1);
}

TEST_F(SdmCompositionPlannerTest,
       SolidColorLayerRoundsFloatChannelsAndForcesClientComposition) {
  const IRect full_frame{0, 0, kTestLayerWidth, kTestLayerHeight};
  HwcLayer
      wallpaper = CompositorTestUtils::CreateLayer(&display, full_frame, 0,
                                                   CompositionType::kDevice);
  HwcLayer solid_layer(nullptr);
  HwcLayer::LayerProperties props{};
  props.composition_type = CompositionType::kSolidColor;
  props.solid_color = SolidColor{
      .r = kSolidRed,
      .g = kSolidGreen,
      .b = kSolidBlue,
      .a = kSolidAlpha,
  };
  solid_layer.SetLayerProperties(props);
  ON_CALL(display, GetOrderLayersByZPos())
      .WillByDefault(
          Return(std::vector<const HwcLayer*>{&wallpaper, &solid_layer}));

  sdm::SDMColor captured_color{};
  EXPECT_CALL(layer_intf,
              SetLayerCompositionType(kTestSdmDisplayId, kFirstSdmLayerId,
                                      kSdmCompositionDevice))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  EXPECT_CALL(layer_intf,
              SetLayerColor(kTestSdmDisplayId, kSecondSdmLayerId, _))
      .Times(1)
      .WillOnce(DoAll(SaveArg<2>(&captured_color), Return(sdm::kErrorNone)));
  EXPECT_CALL(layer_intf,
              SetLayerCompositionType(kTestSdmDisplayId, kSecondSdmLayerId,
                                      kSdmCompositionClient))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));

  auto validation = planner->ValidateDisplay(&display);

  // Verify float [0, 1] channels were scaled by 255.0F and rounded to nearest
  // integer (0.5 -> 127.5 -> 128, 0.25 -> 63.75 -> 64, 0.75 -> 191.25 -> 191).
  EXPECT_EQ(captured_color.r, kExpectedRed);
  EXPECT_EQ(captured_color.g, kExpectedGreen);
  EXPECT_EQ(captured_color.b, kExpectedBlue);
  EXPECT_EQ(captured_color.a, kExpectedAlpha);

  // Verify only the solid-color layer is forced to kClient while the sibling
  // device layer remains kDevice (ruling out whole-display flattening).
  EXPECT_EQ(validation.composition.flatten_reason,
            CompositionPlanner::FlattenReason::kNone);
  ASSERT_EQ(validation.composition.composition_types.size(), 2U);
  EXPECT_EQ(validation.composition.composition_types.at(&wallpaper),
            CompositionType::kDevice);
  EXPECT_EQ(validation.composition.composition_types.at(&solid_layer),
            CompositionType::kClient);
  ASSERT_NE(validation.composition.composition_plan, nullptr);
  EXPECT_EQ(validation.composition.composition_plan->plan.size(), 2U);
  EXPECT_EQ(validation.composition.composition_plan->client_z_order, 1);
}

TEST_F(SdmCompositionPlannerTest,
       UpdateLayerDataspaceReconstructsStandardTransferAndRangeForSdm) {
  HwcLayer layer(nullptr);
  ON_CALL(display, GetOrderLayersByZPos())
      .WillByDefault(Return(std::vector<const HwcLayer*>{&layer}));

  struct DataspaceTestCase {
    HwcColorspace colorspace;
    TransferFunction transfer;
    BufferSampleRange range;
    int32_t expected_dataspace;
  };

  // UpdateLayerDataspace ORs HAL_DATASPACE_STANDARD_*,
  // HAL_DATASPACE_TRANSFER_*, and HAL_DATASPACE_RANGE_* from HwcLayer and
  // BufferInfo fields.
  const std::vector<DataspaceTestCase> cases = {
      {HwcColorspace::kBt709, TransferFunction::kSrgb,
       BufferSampleRange::kFullRange,
       HAL_DATASPACE_STANDARD_BT709 | HAL_DATASPACE_TRANSFER_SRGB |
           HAL_DATASPACE_RANGE_FULL},
      {HwcColorspace::kBt601, TransferFunction::kSmpte170M,
       BufferSampleRange::kLimitedRange,
       HAL_DATASPACE_STANDARD_BT601_625 | HAL_DATASPACE_TRANSFER_SMPTE_170M |
           HAL_DATASPACE_RANGE_LIMITED},
      {HwcColorspace::kDciP3, TransferFunction::kSrgb,
       BufferSampleRange::kFullRange,
       HAL_DATASPACE_STANDARD_DCI_P3 | HAL_DATASPACE_TRANSFER_SRGB |
           HAL_DATASPACE_RANGE_FULL},
      {HwcColorspace::kBt2020, TransferFunction::kPq,
       BufferSampleRange::kLimitedRange,
       HAL_DATASPACE_STANDARD_BT2020 | HAL_DATASPACE_TRANSFER_ST2084 |
           HAL_DATASPACE_RANGE_LIMITED},
      {HwcColorspace::kBt2020, TransferFunction::kHlg,
       BufferSampleRange::kFullRange,
       HAL_DATASPACE_STANDARD_BT2020 | HAL_DATASPACE_TRANSFER_HLG |
           HAL_DATASPACE_RANGE_FULL},
      {HwcColorspace::kDefault, TransferFunction::kUnknown,
       BufferSampleRange::kUndefined, HAL_DATASPACE_UNKNOWN},
  };

  for (const auto& tc : cases) {
    HwcLayer::LayerProperties props{};
    props.buffer = HwcLayer::Buffer{};
    props.composition_type = CompositionType::kDevice;
    props.colorspace = tc.colorspace;
    props.transfer_func = tc.transfer;
    props.sample_range = tc.range;
    layer.SetLayerProperties(props);

    EXPECT_CALL(layer_intf,
                SetLayerDataspace(kTestSdmDisplayId, kFirstSdmLayerId,
                                  tc.expected_dataspace))
        .Times(1)
        .WillOnce(Return(sdm::kErrorNone));

    (void)planner->ValidateDisplay(&display);
  }
}

TEST_F(SdmCompositionPlannerTest,
       UpdateLayerBrightnessAppliesWhenSetAndOmitsWhenUnset) {
  HwcLayer layer(nullptr);
  ON_CALL(display, GetOrderLayersByZPos())
      .WillByDefault(Return(std::vector<const HwcLayer*>{&layer}));

  HwcLayer::LayerProperties props{};
  props.buffer = HwcLayer::Buffer{};
  props.composition_type = CompositionType::kDevice;
  layer.SetLayerProperties(props);

  // SetLayerBrightness must only be called when LayerData::brightness is set.
  EXPECT_CALL(layer_intf, SetLayerBrightness(_, _, _)).Times(0);
  (void)planner->ValidateDisplay(&display);

  props.brightness = kTestBrightness;
  layer.SetLayerProperties(props);
  EXPECT_CALL(layer_intf, SetLayerBrightness(kTestSdmDisplayId,
                                             kFirstSdmLayerId, kTestBrightness))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  (void)planner->ValidateDisplay(&display);
}

TEST_F(SdmCompositionPlannerTest,
       ValidateDisplaySkipsSetReadbackBufferWhenWritebackAbsent) {
  EXPECT_CALL(settings_intf, SetReadbackBuffer(_, _, _)).Times(0);

  (void)planner->ValidateDisplay(&display);
}

TEST_F(SdmCompositionPlannerTest,
       ValidateDisplayStagesReadbackBufferAndDeduplicatesRepeatValidate) {
  SnapHandle readback_snap_handle{};
  SharedFd acquire_fence = MakeSharedFd(DupFd(STDIN_FILENO));
  auto writeback = CreateWriteback(&readback_snap_handle, acquire_fence);
  ON_CALL(display, GetWriteback()).WillByDefault(Return(writeback));

  std::shared_ptr<sdm::Fence> captured_fence;
  EXPECT_CALL(settings_intf,
              SetReadbackBuffer(kTestSdmDisplayId, &readback_snap_handle, _))
      .Times(1)
      .WillOnce(DoAll(SaveArg<2>(&captured_fence), Return(sdm::kErrorNone)));

  (void)planner->ValidateDisplay(&display);
  EXPECT_NE(captured_fence, nullptr);
  EXPECT_FALSE(writeback->IsBufferConsumed());

  // A repeated ValidateDisplay before PresentDisplay with the same armed
  // HwcWriteback must not call SetReadbackBuffer a second time.
  EXPECT_CALL(settings_intf, SetReadbackBuffer(_, _, _)).Times(0);
  (void)planner->ValidateDisplay(&display);
}

TEST_F(SdmCompositionPlannerTest,
       ValidateDisplayKeepsArmedSnapAllocHandleAliveUntilConsumed) {
  SnapHandle readback_snap_handle{};
  std::weak_ptr<PrimeFdsSharedBase> weak_snap_handle;
  auto writeback = CreateWriteback(&readback_snap_handle, nullptr,
                                   &weak_snap_handle);
  std::shared_ptr<HwcWriteback> active_writeback = writeback;
  ON_CALL(display, GetWriteback()).WillByDefault([&active_writeback]() {
    return active_writeback;
  });

  EXPECT_CALL(settings_intf,
              SetReadbackBuffer(kTestSdmDisplayId, &readback_snap_handle, _))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));

  (void)planner->ValidateDisplay(&display);

  // Even if HwcDisplay drops its HwcWriteback before commit (e.g. overwritten)
  // and ValidateDisplay runs again without a new writeback buffer,
  // SdmCompositionPlanner retains armed_writeback_ so the buffer's
  // SnapAllocHandle stays alive while queued in SDM.
  active_writeback.reset();
  writeback.reset();
  EXPECT_CALL(settings_intf, SetReadbackBuffer(_, _, _)).Times(0);
  (void)planner->ValidateDisplay(&display);
  EXPECT_FALSE(weak_snap_handle.expired());

  // Staging and consuming a new readback buffer releases the previous handle.
  SnapHandle next_snap_handle{};
  std::weak_ptr<PrimeFdsSharedBase> weak_next_handle;
  auto next_writeback = CreateWriteback(&next_snap_handle, nullptr,
                                        &weak_next_handle);
  active_writeback = next_writeback;
  EXPECT_CALL(settings_intf,
              SetReadbackBuffer(kTestSdmDisplayId, &next_snap_handle, _))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  (void)planner->ValidateDisplay(&display);
  EXPECT_TRUE(weak_snap_handle.expired());

  (void)next_writeback->ConsumeBuffer();
  active_writeback.reset();
  next_writeback.reset();
  EXPECT_CALL(settings_intf, SetReadbackBuffer(_, _, _)).Times(0);
  (void)planner->ValidateDisplay(&display);
  EXPECT_TRUE(weak_next_handle.expired());
}

TEST_F(SdmCompositionPlannerTest,
       ValidateDisplayDisarmsWritebackWhenSetReadbackBufferFails) {
  SnapHandle readback_snap_handle{};
  auto writeback = CreateWriteback(&readback_snap_handle);
  ON_CALL(display, GetWriteback()).WillByDefault(Return(writeback));

  EXPECT_CALL(settings_intf,
              SetReadbackBuffer(kTestSdmDisplayId, &readback_snap_handle, _))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNotSupported));

  (void)planner->ValidateDisplay(&display);
  EXPECT_TRUE(writeback->IsBufferConsumed());
}

TEST_F(SdmCompositionPlannerTest,
       ValidateDisplayDecorationLayerForwardsTypeToSdm) {
  const IRect full_frame{0, 0, kTestLayerWidth, kTestLayerHeight};
  HwcLayer decor_layer = CompositorTestUtils::
      CreateLayer(&display, full_frame, 1, CompositionType::kDisplayDecoration);
  std::vector<const HwcLayer*> layers = {&decor_layer};
  ON_CALL(display, GetOrderLayersByZPos()).WillByDefault(Return(layers));

  EXPECT_CALL(layer_intf,
              SetLayerCompositionType(kTestSdmDisplayId, kFirstSdmLayerId,
                                      kSdmCompositionDisplayDecoration))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));

  auto result = planner->ValidateDisplay(&display);
  ASSERT_EQ(result.composition.composition_types.size(), 1U);
  EXPECT_EQ(result.composition.composition_types[&decor_layer],
            CompositionType::kDisplayDecoration);
}

TEST_F(SdmCompositionPlannerTest, DisplayDecorationSkipsUnchangedBuffer) {
  SnapHandle snap_handle{};
  auto alloc_handle = SnapAllocHandle::Create(
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      reinterpret_cast<buffer_handle_t>(&snap_handle));

  HwcLayer decor_layer(nullptr);
  ON_CALL(display, GetOrderLayersByZPos())
      .WillByDefault(Return(std::vector<const HwcLayer*>{&decor_layer}));

  HwcLayer::LayerProperties props{};
  props.buffer = HwcLayer::Buffer{
      .bi =
          BufferInfo{
              .width = kTestLayerWidth,
              .height = kTestLayerHeight,
              .format = DRM_FORMAT_R8,
              .fds_shared = alloc_handle,
          },
      .fb = nullptr,
      .fence = nullptr,
  };
  props.composition_type = CompositionType::kDisplayDecoration;
  decor_layer.SetLayerProperties(props);

  EXPECT_CALL(layer_intf, SetLayerBuffer(kTestSdmDisplayId, kFirstSdmLayerId,
                                         &snap_handle, _))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  (void)planner->ValidateDisplay(&display);

  // Unchanged buffer on subsequent frames must not re-call SetLayerBuffer for
  // kDisplayDecoration.
  EXPECT_CALL(layer_intf, SetLayerBuffer(_, _, _, _)).Times(0);
  (void)planner->ValidateDisplay(&display);
}

TEST_F(SdmCompositionPlannerTest, DisplayDecorationUpdatesOnBufferChange) {
  SnapHandle first_snap_handle{};
  SnapHandle second_snap_handle{};
  auto first_alloc_handle = SnapAllocHandle::Create(
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      reinterpret_cast<buffer_handle_t>(&first_snap_handle));
  auto second_alloc_handle = SnapAllocHandle::Create(
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      reinterpret_cast<buffer_handle_t>(&second_snap_handle));

  HwcLayer decor_layer(nullptr);
  ON_CALL(display, GetOrderLayersByZPos())
      .WillByDefault(Return(std::vector<const HwcLayer*>{&decor_layer}));

  HwcLayer::Buffer staged_buf{
      .bi =
          BufferInfo{
              .width = kTestLayerWidth,
              .height = kTestLayerHeight,
              .format = DRM_FORMAT_R8,
              .fds_shared = first_alloc_handle,
          },
      .fb = nullptr,
      .fence = nullptr,
  };

  HwcLayer::LayerProperties props{};
  props.buffer = staged_buf;
  props.composition_type = CompositionType::kDisplayDecoration;
  decor_layer.SetLayerProperties(props);

  EXPECT_CALL(layer_intf, SetLayerBuffer(kTestSdmDisplayId, kFirstSdmLayerId,
                                         &first_snap_handle, _))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  (void)planner->ValidateDisplay(&display);

  staged_buf.bi.fds_shared = second_alloc_handle;
  HwcLayer::LayerProperties buffer_update_props{};
  buffer_update_props.buffer = staged_buf;
  decor_layer.SetLayerProperties(buffer_update_props);

  EXPECT_CALL(layer_intf, SetLayerBuffer(kTestSdmDisplayId, kFirstSdmLayerId,
                                         &second_snap_handle, _))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  (void)planner->ValidateDisplay(&display);
}

TEST_F(SdmCompositionPlannerTest,
       UpdateLayerSurfaceDamageForwardsDamageRectsToSdm) {
  constexpr IRect kDamageRect{0, 0, kTestLayerWidth, kTestLayerHeight};
  HwcLayer layer(nullptr);
  ON_CALL(display, GetOrderLayersByZPos())
      .WillByDefault(Return(std::vector<const HwcLayer*>{&layer}));

  HwcLayer::LayerProperties props{};
  props.buffer = HwcLayer::Buffer{};
  props.composition_type = CompositionType::kDevice;
  props.damage = DamageInfo{
      .dmg_rects = {kDamageRect},
  };
  layer.SetLayerProperties(props);

  EXPECT_CALL(layer_intf,
              SetLayerSurfaceDamage(kTestSdmDisplayId, kFirstSdmLayerId,
                                    SdmRegionEq({kDamageRect})))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  (void)planner->ValidateDisplay(&display);
}

TEST_F(SdmCompositionPlannerTest,
       UpdateLayerSurfaceDamageForwardsMultipleDamageRectsToSdm) {
  constexpr IRect kFirstDamageRect{10, 20, 300, 400};
  constexpr IRect kSecondDamageRect{500, 600, 900, 1000};

  HwcLayer layer(nullptr);
  ON_CALL(display, GetOrderLayersByZPos())
      .WillByDefault(Return(std::vector<const HwcLayer*>{&layer}));

  HwcLayer::LayerProperties props{};
  props.buffer = HwcLayer::Buffer{};
  props.composition_type = CompositionType::kDevice;
  props.damage = DamageInfo{
      .dmg_rects = {kFirstDamageRect, kSecondDamageRect},
  };
  layer.SetLayerProperties(props);

  EXPECT_CALL(layer_intf,
              SetLayerSurfaceDamage(kTestSdmDisplayId, kFirstSdmLayerId,
                                    SdmRegionEq(
                                        {kFirstDamageRect, kSecondDamageRect})))
      .Times(1)
      .WillOnce(Return(sdm::kErrorNone));
  (void)planner->ValidateDisplay(&display);
}

}  // namespace
}  // namespace android::drm_hwcomposer
