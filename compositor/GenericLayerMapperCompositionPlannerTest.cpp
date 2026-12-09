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

// NOLINTBEGIN(readability-magic-numbers)

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <drm/drm_fourcc.h>
#include <xf86drmMode.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "bufferinfo/BufferInfo.h"
#include "compositor/CompositionPlanner.h"
#include "compositor/CompositorTestUtils.h"
#include "compositor/DisplayInfo.h"
#include "compositor/GenericLayerMapperCompositionPlanner.h"
#include "compositor/LayerData.h"
#include "compositor/mapper/LayerMapper.h"
#include "drm/CommitStatus.h"
#include "drm/DrmDevice.h"
#include "drm/DrmPlane.h"
#include "drm/DrmTestUtils.h"
#include "hwc/HwcLayer.h"
#include "utils/ColorUtil.h"
#include "utils/TestUtils.h"
#include "utils/properties.h"

namespace android::drm_hwcomposer {
namespace {

using ::testing::_;
using ::testing::Contains;
using ::testing::Field;
using ::testing::Pair;
using ::testing::Return;
using ::testing::ReturnRef;
using ::testing::ReturnRefOfCopy;

#ifndef DRM_FORMAT_P010
#define DRM_FORMAT_P010 fourcc_code('P', '0', '1', '0')
#endif

constexpr float kOpaque = 1.0F;
constexpr float kLayerCached = 0.0F;

const std::shared_ptr<const HalColorTransformMatrix>
    kIdentityCtm = std::make_shared<const HalColorTransformMatrix>(
        kIdentityMatrix);

// clang-format off
constexpr const HalColorTransformMatrix kOffsetMatrix = {
    1.0F, 0.0F, 0.0F, 0.0F,
    0.0F, 1.0F, 0.0F, 0.0F,
    0.0F, 0.0F, 1.0F, 0.0F,
    1.0F, 0.0F, 0.0F, 1.0F, // [12] == 1.0F is the offset.
};
// clang-format on

const std::shared_ptr<const HalColorTransformMatrix>
    kOffsetCtm = std::make_shared<const HalColorTransformMatrix>(kOffsetMatrix);
}  // namespace

TEST(GenericLayerMapperCompositionPlannerTest,
     SingleLayerShouldDeviceComposite) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 1920,
                                                           .bottom = 1080},
                                                     /*z_order=*/0,
                                                     CompositionType::kDevice);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(std::vector<const HwcLayer*>{&layer1}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::CompositionTypeMap{
                {&layer1, CompositionType::kDevice}}));
  EXPECT_FALSE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     FlatteningForcesClientComposition) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 1920,
                                                           .bottom = 1080},
                                                     /*z_order=*/0,
                                                     CompositionType::kDevice);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(std::vector<const HwcLayer*>{&layer1}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeFlatteningController flatcon;
  flatcon.SetShouldFlatten(true);

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(&flatcon));
  ASSERT_TRUE(flatcon.ShouldFlatten());

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::CompositionTypeMap{
                {&layer1, CompositionType::kClient}}));
  EXPECT_FALSE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     DifferentColorspacesForcesClientComposition) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 1920,
                                                           .bottom = 1080},
                                                     /*z_order=*/0,
                                                     CompositionType::kDevice,
                                                     /*alpha=*/kOpaque,
                                                     DRM_FORMAT_NV12);
  HwcLayer::LayerProperties props1;
  props1.colorspace = HwcColorspace::kBt709;
  layer1.SetLayerProperties(props1);

  HwcLayer layer2 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 1920,
                                                           .bottom = 1080},
                                                     /*z_order=*/1,
                                                     CompositionType::kDevice,
                                                     /*alpha=*/kOpaque);
  // Assign a different colorspace to layer2. When per-plane color pipelines
  // are unsupported (UseColorPipeline == false), mixed colorspaces across
  // layers force the planner to flatten the scene to client composition.
  HwcLayer::LayerProperties props2;
  props2.colorspace = HwcColorspace::kBt2020;
  layer2.SetLayerProperties(props2);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(std::vector<const HwcLayer*>{&layer1, &layer2}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, UseColorPipeline()).WillRepeatedly(Return(false));

  auto result = planner.ValidateDisplay(&mock_display);

  EXPECT_EQ(result.composition.composition_types,
            (CompositionPlanner::CompositionTypeMap{
                {&layer1, CompositionType::kClient},
                {&layer2, CompositionType::kClient}}));
  EXPECT_EQ(result.composition.flatten_reason,
            CompositionPlanner::FlattenReason::kNoPerPlaneColorspaceSupport);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     DifferentColorspacesSupportedWithColorPipeline) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 1920,
                                                           .bottom = 1080},
                                                     /*z_order=*/0,
                                                     CompositionType::kDevice,
                                                     /*alpha=*/kOpaque,
                                                     DRM_FORMAT_NV12);
  HwcLayer::LayerProperties props1;
  props1.colorspace = HwcColorspace::kBt709;
  layer1.SetLayerProperties(props1);

  HwcLayer layer2 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 1920,
                                                           .bottom = 1080},
                                                     /*z_order=*/1,
                                                     CompositionType::kDevice,
                                                     /*alpha=*/kOpaque);
  HwcLayer::LayerProperties props2;
  props2.colorspace = HwcColorspace::kBt2020;
  layer2.SetLayerProperties(props2);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(std::vector<const HwcLayer*>{&layer1, &layer2}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, UseColorPipeline()).WillRepeatedly(Return(true));

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto result = planner.ValidateDisplay(&mock_display);

  EXPECT_EQ(result.composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&layer1, CompositionType::kDevice},
                                    {&layer2, CompositionType::kDevice}}));
  EXPECT_EQ(result.composition.flatten_reason,
            CompositionPlanner::FlattenReason::kNone);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     SameGamutColorspacesDoNotFlattenWithoutColorPipeline) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer
      underlay_nv12 = CompositorTestUtils::CreateLayer(&mock_display,
                                                       IRect{.left = 0,
                                                             .top = 0,
                                                             .right = 1920,
                                                             .bottom = 1080},
                                                       /*z_order=*/0,
                                                       CompositionType::kDevice,
                                                       /*alpha=*/kOpaque,
                                                       DRM_FORMAT_NV12);
  HwcLayer::LayerProperties props_nv12;
  props_nv12.colorspace = HwcColorspace::kBt601;
  underlay_nv12.SetLayerProperties(props_nv12);

  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 1920,
                                                           .bottom = 1080},
                                                     /*z_order=*/1,
                                                     CompositionType::kDevice,
                                                     /*alpha=*/kOpaque);
  HwcLayer::LayerProperties props1;
  props1.colorspace = HwcColorspace::kDefault;
  layer1.SetLayerProperties(props1);

  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/2,
                                                     CompositionType::kCursor);
  HwcLayer::LayerProperties props_cursor;
  props_cursor.colorspace = HwcColorspace::kBt709;
  cursor.SetLayerProperties(props_cursor);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(
          std::vector<const HwcLayer*>{&underlay_nv12, &layer1, &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, UseColorPipeline()).WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillOnce(Return(false));
  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto result = planner.ValidateDisplay(&mock_display);

  EXPECT_EQ(result.composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&underlay_nv12, CompositionType::kDevice},
                                    {&layer1, CompositionType::kDevice},
                                    {&cursor, CompositionType::kCursor}}));
  EXPECT_TRUE(result.composition.cursor_plane_validated);
  EXPECT_EQ(result.composition.flatten_reason,
            CompositionPlanner::FlattenReason::kNone);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     CtmByGpuForcesClientComposition) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);

  MockCompositorDisplay mock_display;

  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 1920,
                                                           .bottom = 1080},
                                                     /*z_order=*/0,
                                                     CompositionType::kDevice);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(std::vector<const HwcLayer*>{&layer1}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  // CTM by GPU forces the entire layer stack to GPU composite even if there's
  // only one device-compositable layer and thus should device composite.
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(true));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::CompositionTypeMap{
                {&layer1, CompositionType::kClient}}));
  EXPECT_FALSE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     GpuScalingRequiredForcesClientcomposition) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer scaled_underlay_candidate(&mock_display);
  {
    uint32_t width = 1920;
    uint32_t height = 1080;

    HwcLayer::LayerProperties props{
        .buffer = HwcLayer::Buffer{.bi = BufferInfo{.width = width,
                                                    .height = height,
                                                    // NV12 is an underlay
                                                    // candidate.
                                                    .format = DRM_FORMAT_NV12},
                                   .fb = std::make_shared<MockFbIdHandle>()},
        .composition_type = CompositionType::kDevice,
        .display_frame = DstRectInfo{.i_rect = IRect{.left = 0,
                                                     .top = 0,
                                                     .right = static_cast<
                                                         int32_t>(width),
                                                     .bottom = static_cast<
                                                         int32_t>(height)}},
        .alpha = kOpaque,
        .source_crop = SrcRectInfo{.f_rect = FRect{.left = 0.0F,
                                                   .top = 0.0F,
                                                   // Scaling required.
                                                   .right = static_cast<float>(
                                                                width) /
                                                            2.0F,
                                                   .bottom = static_cast<float>(
                                                                 height) /
                                                             2.0F}},
        .z_order = 0,
    };
    scaled_underlay_candidate.SetLayerProperties(props);
  }

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(
          Return(std::vector<const HwcLayer*>{&scaled_underlay_candidate}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  // |scaled_underlay_candidate| requires scaling due to its source crop, and
  // with ForcedScalingWithGpu() being true the layer is going to be forced into
  // GPU composition.
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(true));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::CompositionTypeMap{
                {&scaled_underlay_candidate, CompositionType::kClient}}));
  EXPECT_FALSE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest, SingleLayerAndCursor) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 1920,
                                                           .bottom = 1080},
                                                     /*z_order=*/0,
                                                     CompositionType::kDevice);
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/1,
                                                     CompositionType::kCursor);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(std::vector<const HwcLayer*>{&layer1, &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillOnce(Return(false));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&layer1, CompositionType::kDevice},
                                    {&cursor, CompositionType::kCursor}}));
  EXPECT_TRUE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     SingleLayerAndCursorNonIdentityCTMFallback) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 1920,
                                                           .bottom = 1080},
                                                     /*z_order=*/0,
                                                     CompositionType::kDevice);
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/1,
                                                     CompositionType::kCursor);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(std::vector<const HwcLayer*>{&layer1, &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  // Cursor with non-identity color transform should use the device plane
  // instead.
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillOnce(Return(true));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&layer1, CompositionType::kDevice},
                                    {&cursor, CompositionType::kDevice}}));
  EXPECT_FALSE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     SingleLayerAndCursorCtmWithOffsetFallback) {
  ScopedTestProperty
      bugfix_cursor_ctm_offset("vendor.hwc.drm.bugfix_cursor_ctm_offset",
                               "true");
  ASSERT_TRUE(Properties::BugfixCursorCtmOffset());

  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 1920,
                                                           .bottom = 1080},
                                                     /*z_order=*/0,
                                                     CompositionType::kDevice);
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/1,
                                                     CompositionType::kCursor);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillRepeatedly(Return(std::vector<const HwcLayer*>{&layer1, &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  // CTM with offset in any translation channel (indices 12, 13, 14) should fall
  // back to client composition.
  for (uint32_t idx : {12U, 13U, 14U}) {
    HalColorTransformMatrix offset_ctm = *kOffsetCtm;
    offset_ctm[12] = 0.0F;
    offset_ctm[idx] = 1.0F;
    ASSERT_TRUE(ColorUtil::HasOffset(offset_ctm));
    EXPECT_CALL(mock_display, GetColorTransformMatrix())
        .WillRepeatedly(
            Return(std::make_shared<HalColorTransformMatrix>(offset_ctm)));

    auto [composition, _] = planner.ValidateDisplay(&mock_display);
    EXPECT_EQ(composition.composition_types,
              (CompositionPlanner::
                   CompositionTypeMap{{&layer1, CompositionType::kClient},
                                      {&cursor, CompositionType::kClient}}));
    EXPECT_FALSE(composition.cursor_plane_validated);
  }
}

TEST(GenericLayerMapperCompositionPlannerTest,
     SingleLayerAndCursorInvalidCursorLayerFallback) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 1920,
                                                           .bottom = 1080},
                                                     /*z_order=*/0,
                                                     CompositionType::kDevice);
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/1,
                                                     CompositionType::kCursor);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(std::vector<const HwcLayer*>{&layer1, &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  // Have the cursor layer reject the layer data from the cursor layer.
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/false);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  ON_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillByDefault(Return(false));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&layer1, CompositionType::kDevice},
                                    {&cursor, CompositionType::kDevice}}));
  EXPECT_FALSE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     SingleLayerAndCursorTestFailFallback) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 1920,
                                                           .bottom = 1080},
                                                     /*z_order=*/0,
                                                     CompositionType::kDevice);
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/1,
                                                     CompositionType::kCursor);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(std::vector<const HwcLayer*>{&layer1, &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  // Cursor should be valid for the layer, but the test commit should trigger
  // the fallback.
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/false);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  ON_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillByDefault(Return(false));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  // Any test compositions mapping the cursor to the cursor plane should fail.
  EXPECT_CALL(mock_display,
              TestComposition(
                  Field(&CompositionPlanner::ValidatedComposition::
                            composition_types,
                        Contains(Pair(&cursor, CompositionType::kCursor)))))
      .WillRepeatedly(Return(CommitStatus::InternalFailure()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  // The cursor layer should be mapped to the device layer instead.
  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&layer1, CompositionType::kDevice},
                                    {&cursor, CompositionType::kDevice}}));
  EXPECT_FALSE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     SingleLayerAndCursorTestFailAll) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 1920,
                                                           .bottom = 1080},
                                                     /*z_order=*/0,
                                                     CompositionType::kDevice);
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/1,
                                                     CompositionType::kCursor);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(std::vector<const HwcLayer*>{&layer1, &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  // Cursor should be valid for the layer, but the test commit should trigger
  // the fallback.
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/false);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  ON_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillByDefault(Return(false));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  // All test compositions should fail.
  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::InternalFailure()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  // The cursor layer should be mapped to client instead.
  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&layer1, CompositionType::kClient},
                                    {&cursor, CompositionType::kClient}}));
  EXPECT_FALSE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest, LayerCachingDeviceOcclusion) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  // Task bar and window are cached (alpha of 0.0F).
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/4,
                                                     CompositionType::kCursor);
  HwcLayer
      status_bar = CompositorTestUtils::CreateLayer(&mock_display,
                                                    IRect{.left = 0,
                                                          .top = 0,
                                                          .right = 1920,
                                                          .bottom = 52},
                                                    /*z_order=*/3,
                                                    CompositionType::kDevice,
                                                    /*alpha=*/kOpaque);
  HwcLayer task_bar_cached = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 0, .top = 920, .right = 1920, .bottom = 1080},
                  /*z_order=*/2, CompositionType::kDevice,
                  /*alpha=*/kLayerCached);
  HwcLayer
      window_cached = CompositorTestUtils::CreateLayer(&mock_display,
                                                       IRect{.left = 300,
                                                             .top = 300,
                                                             .right = 900,
                                                             .bottom = 900},
                                                       /*z_order=*/1,
                                                       CompositionType::kDevice,
                                                       /*alpha=*/kLayerCached);
  HwcLayer
      wallpaper = CompositorTestUtils::CreateLayer(&mock_display,
                                                   IRect{.left = 0,
                                                         .top = 0,
                                                         .right = 1920,
                                                         .bottom = 1080},
                                                   /*z_order=*/0,
                                                   CompositionType::kDevice,
                                                   /*alpha=*/kOpaque);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(std::vector<const HwcLayer*>{&wallpaper, &window_cached,
                                                    &task_bar_cached,
                                                    &status_bar, &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillOnce(Return(false));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  // Cached layers (window, task bar) are supposed to be device occluded if
  // possible.
  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&wallpaper, CompositionType::kClient},
                                    {&window_cached,
                                     CompositionType::kDeviceOccluded},
                                    {&task_bar_cached,
                                     CompositionType::kDeviceOccluded},
                                    {&status_bar, CompositionType::kClient},
                                    {&cursor, CompositionType::kCursor}}));
  EXPECT_TRUE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     NoDeviceOcclusionForCachedClientLayer) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  // Task bar and window are cached, but are marked as client composited, which
  // must be respected.
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/4,
                                                     CompositionType::kCursor);
  HwcLayer
      status_bar = CompositorTestUtils::CreateLayer(&mock_display,
                                                    IRect{.left = 0,
                                                          .top = 0,
                                                          .right = 1920,
                                                          .bottom = 52},
                                                    /*z_order=*/3,
                                                    CompositionType::kDevice,
                                                    /*alpha=*/kOpaque);
  HwcLayer task_bar_cached = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 0, .top = 920, .right = 1920, .bottom = 1080},
                  /*z_order=*/2, CompositionType::kClient,
                  /*alpha=*/kLayerCached);
  HwcLayer
      window_cached = CompositorTestUtils::CreateLayer(&mock_display,
                                                       IRect{.left = 300,
                                                             .top = 300,
                                                             .right = 900,
                                                             .bottom = 900},
                                                       /*z_order=*/1,
                                                       CompositionType::kClient,
                                                       /*alpha=*/kLayerCached);
  HwcLayer
      wallpaper = CompositorTestUtils::CreateLayer(&mock_display,
                                                   IRect{.left = 0,
                                                         .top = 0,
                                                         .right = 1920,
                                                         .bottom = 1080},
                                                   /*z_order=*/0,
                                                   CompositionType::kDevice,
                                                   /*alpha=*/kOpaque);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(std::vector<const HwcLayer*>{&wallpaper, &window_cached,
                                                    &task_bar_cached,
                                                    &status_bar, &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillOnce(Return(false));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  // Cached layers (window, task bar) are marked kClient by SF and must be
  // respected.
  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&wallpaper, CompositionType::kClient},
                                    {&window_cached, CompositionType::kClient},
                                    {&task_bar_cached,
                                     CompositionType::kClient},
                                    {&status_bar, CompositionType::kClient},
                                    {&cursor, CompositionType::kCursor}}));
  EXPECT_TRUE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest, Underlay) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/4,
                                                     CompositionType::kCursor);
  HwcLayer
      status_bar = CompositorTestUtils::CreateLayer(&mock_display,
                                                    IRect{.left = 0,
                                                          .top = 0,
                                                          .right = 1920,
                                                          .bottom = 52},
                                                    /*z_order=*/3,
                                                    CompositionType::kDevice,
                                                    /*alpha=*/kOpaque);
  HwcLayer
      wallpaper = CompositorTestUtils::CreateLayer(&mock_display,
                                                   IRect{.left = 0,
                                                         .top = 0,
                                                         .right = 1920,
                                                         .bottom = 1080},
                                                   /*z_order=*/0,
                                                   CompositionType::kDevice,
                                                   /*alpha=*/kOpaque);
  // Underlay candidates are always sent at the bottom of the layer stack.
  HwcLayer underlayed_nv12 = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 400, .top = 400, .right = 900, .bottom = 900},
                  /*z_order=*/0, CompositionType::kDevice,
                  /*alpha=*/kOpaque, DRM_FORMAT_NV12);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(
          Return(std::vector<const HwcLayer*>{&underlayed_nv12, &wallpaper,
                                              &status_bar, &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillOnce(Return(false));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  // Underlay layer should be device composited.
  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&underlayed_nv12,
                                     CompositionType::kDevice},
                                    {&wallpaper, CompositionType::kClient},
                                    {&status_bar, CompositionType::kClient},
                                    {&cursor, CompositionType::kCursor}}));
  EXPECT_TRUE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest, AttemptUnderlayButIneligible) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/4,
                                                     CompositionType::kCursor);
  HwcLayer
      status_bar = CompositorTestUtils::CreateLayer(&mock_display,
                                                    IRect{.left = 0,
                                                          .top = 0,
                                                          .right = 1920,
                                                          .bottom = 52},
                                                    /*z_order=*/3,
                                                    CompositionType::kDevice,
                                                    /*alpha=*/kOpaque);
  HwcLayer
      wallpaper = CompositorTestUtils::CreateLayer(&mock_display,
                                                   IRect{.left = 0,
                                                         .top = 0,
                                                         .right = 1920,
                                                         .bottom = 1080},
                                                   /*z_order=*/0,
                                                   CompositionType::kDevice,
                                                   /*alpha=*/kOpaque);
  // Underlay candidates are always sent at the bottom of the layer stack.
  // Set type to kClient so that it is inelibile for device composition.
  HwcLayer underlayed_nv12 = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 400, .top = 400, .right = 900, .bottom = 900},
                  /*z_order=*/0, CompositionType::kClient,
                  /*alpha=*/kOpaque, DRM_FORMAT_NV12);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(
          Return(std::vector<const HwcLayer*>{&underlayed_nv12, &wallpaper,
                                              &status_bar, &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillOnce(Return(false));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  // Underlay layer should be forced into client composition.
  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&underlayed_nv12,
                                     CompositionType::kClient},
                                    {&wallpaper, CompositionType::kClient},
                                    {&status_bar, CompositionType::kClient},
                                    {&cursor, CompositionType::kCursor}}));
  EXPECT_TRUE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest, UnderlayAndLayerCached) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  // Task bar and window are cached.
  // Underlay eligible for device composition.
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/4,
                                                     CompositionType::kCursor);
  HwcLayer
      status_bar = CompositorTestUtils::CreateLayer(&mock_display,
                                                    IRect{.left = 0,
                                                          .top = 0,
                                                          .right = 1920,
                                                          .bottom = 52},
                                                    /*z_order=*/3,
                                                    CompositionType::kClient,
                                                    /*alpha=*/kOpaque);
  HwcLayer task_bar_cached = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 0, .top = 920, .right = 1920, .bottom = 1080},
                  /*z_order=*/2, CompositionType::kDevice,
                  /*alpha=*/kLayerCached);
  HwcLayer
      window_cached = CompositorTestUtils::CreateLayer(&mock_display,
                                                       IRect{.left = 300,
                                                             .top = 300,
                                                             .right = 900,
                                                             .bottom = 900},
                                                       /*z_order=*/2,
                                                       CompositionType::kDevice,
                                                       /*alpha=*/kLayerCached);
  HwcLayer
      wallpaper = CompositorTestUtils::CreateLayer(&mock_display,
                                                   IRect{.left = 0,
                                                         .top = 0,
                                                         .right = 1920,
                                                         .bottom = 1080},
                                                   /*z_order=*/1,
                                                   CompositionType::kDevice,
                                                   /*alpha=*/kOpaque);
  HwcLayer underlayed_nv12 = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 400, .top = 400, .right = 900, .bottom = 900},
                  /*z_order=*/0, CompositionType::kDevice,
                  /*alpha=*/kOpaque, DRM_FORMAT_NV12);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(
          Return(std::vector<const HwcLayer*>{&underlayed_nv12, &wallpaper,
                                              &window_cached, &task_bar_cached,
                                              &status_bar, &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillOnce(Return(false));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&underlayed_nv12,
                                     CompositionType::kDevice},
                                    {&wallpaper, CompositionType::kClient},
                                    {&window_cached,
                                     CompositionType::kDeviceOccluded},
                                    {&task_bar_cached,
                                     CompositionType::kDeviceOccluded},
                                    {&status_bar, CompositionType::kClient},
                                    {&cursor, CompositionType::kCursor}}));
  EXPECT_TRUE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest, HotspotUnderlayAndLayerCached) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  // Task bar and window are cached.
  // Underlay eligible for device composition.
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/4,
                                                     CompositionType::kCursor);
  HwcLayer
      status_bar = CompositorTestUtils::CreateLayer(&mock_display,
                                                    IRect{.left = 0,
                                                          .top = 0,
                                                          .right = 1920,
                                                          .bottom = 52},
                                                    /*z_order=*/3,
                                                    CompositionType::kClient,
                                                    /*alpha=*/kOpaque);
  HwcLayer task_bar_cached = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 0, .top = 920, .right = 1920, .bottom = 1080},
                  /*z_order=*/2, CompositionType::kDevice,
                  /*alpha=*/kLayerCached);
  HwcLayer
      window_cached = CompositorTestUtils::CreateLayer(&mock_display,
                                                       IRect{.left = 300,
                                                             .top = 300,
                                                             .right = 900,
                                                             .bottom = 900},
                                                       /*z_order=*/2,
                                                       CompositionType::kDevice,
                                                       /*alpha=*/kLayerCached);
  HwcLayer
      wallpaper = CompositorTestUtils::CreateLayer(&mock_display,
                                                   IRect{.left = 0,
                                                         .top = 0,
                                                         .right = 1920,
                                                         .bottom = 1080},
                                                   /*z_order=*/1,
                                                   CompositionType::kDevice,
                                                   /*alpha=*/kOpaque);
  HwcLayer underlayed_hotspot = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 400, .top = 400, .right = 900, .bottom = 900},
                  /*z_order=*/0, CompositionType::kDevice,
                  /*alpha=*/kOpaque, DRM_FORMAT_RGBA8888,
                  /*is_active=*/true);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(
          Return(std::vector<const HwcLayer*>{&underlayed_hotspot, &wallpaper,
                                              &window_cached, &task_bar_cached,
                                              &status_bar, &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillOnce(Return(false));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&underlayed_hotspot,
                                     CompositionType::kDevice},
                                    {&wallpaper, CompositionType::kClient},
                                    {&window_cached,
                                     CompositionType::kDeviceOccluded},
                                    {&task_bar_cached,
                                     CompositionType::kDeviceOccluded},
                                    {&status_bar, CompositionType::kClient},
                                    {&cursor, CompositionType::kCursor}}));
  EXPECT_TRUE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     LeftoverLayerWithCachedLayersShouldDeviceComposite) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  // Status bar, task bar and window are cached (alpha of 0.0F).
  // Wallpaper and cursor are not cached.
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/4,
                                                     CompositionType::kCursor);
  HwcLayer status_bar_cached = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 0, .top = 0, .right = 1920, .bottom = 52},
                  /*z_order=*/3, CompositionType::kDevice,
                  /*alpha=*/kLayerCached);
  HwcLayer task_bar_cached = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 0, .top = 920, .right = 1920, .bottom = 1080},
                  /*z_order=*/2, CompositionType::kDevice,
                  /*alpha=*/kLayerCached);
  HwcLayer
      window_cached = CompositorTestUtils::CreateLayer(&mock_display,
                                                       IRect{.left = 300,
                                                             .top = 300,
                                                             .right = 900,
                                                             .bottom = 900},
                                                       /*z_order=*/1,
                                                       CompositionType::kDevice,
                                                       /*alpha=*/kLayerCached);
  HwcLayer
      wallpaper = CompositorTestUtils::CreateLayer(&mock_display,
                                                   IRect{.left = 0,
                                                         .top = 0,
                                                         .right = 1920,
                                                         .bottom = 1080},
                                                   /*z_order=*/0,
                                                   CompositionType::kDevice,
                                                   /*alpha=*/kOpaque);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(
          Return(std::vector<const HwcLayer*>{&wallpaper, &window_cached,
                                              &task_bar_cached,
                                              &status_bar_cached, &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillOnce(Return(false));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  // Cached layers (status bar, window, task bar) are supposed to be device
  // occluded if possible. Since there is only one non-cached, non-device
  // composited layer (the wallper), it should be device composited to avoid GPU
  // composition of a single layer.
  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&wallpaper, CompositionType::kDevice},
                                    {&window_cached,
                                     CompositionType::kDeviceOccluded},
                                    {&task_bar_cached,
                                     CompositionType::kDeviceOccluded},
                                    {&status_bar_cached,
                                     CompositionType::kDeviceOccluded},
                                    {&cursor, CompositionType::kCursor}}));
  EXPECT_TRUE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     LeftoverLayerJustEnoughPlanes) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/4,
                                                     CompositionType::kCursor);
  HwcLayer
      wallpaper = CompositorTestUtils::CreateLayer(&mock_display,
                                                   IRect{.left = 0,
                                                         .top = 0,
                                                         .right = 1920,
                                                         .bottom = 1080},
                                                   /*z_order=*/0,
                                                   CompositionType::kDevice,
                                                   /*alpha=*/kOpaque);
  // Underlay candidates are always sent at the bottom of the layer stack.
  HwcLayer underlayed_nv12 = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 400, .top = 400, .right = 900, .bottom = 900},
                  /*z_order=*/0, CompositionType::kDevice,
                  /*alpha=*/kOpaque, DRM_FORMAT_NV12);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(
          Return(std::vector<const HwcLayer*>{&underlayed_nv12, &wallpaper,
                                              &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  // Just enough planes to fit both layers onto overlay.
  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(2));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillOnce(Return(false));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  // Underlay layer should be device composited.
  // Leftover wallpaper layer should be device composited.
  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&underlayed_nv12,
                                     CompositionType::kDevice},
                                    {&wallpaper, CompositionType::kDevice},
                                    {&cursor, CompositionType::kCursor}}));
  EXPECT_TRUE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest, ShortCircuited) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 1920,
                                                           .bottom = 1080},
                                                     /*z_order=*/0,
                                                     CompositionType::kDevice);
  HwcLayer layer2 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 100,
                                                           .top = 100,
                                                           .right = 600,
                                                           .bottom = 600},
                                                     /*z_order=*/1,
                                                     CompositionType::kClient);
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/2,
                                                     CompositionType::kCursor);
  std::vector<const HwcLayer*> ordered_layer_ptrs = {&layer1, &layer2, &cursor};
  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(ordered_layer_ptrs));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillOnce(Return(false));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  // Set up the composition cache mocking a previous identical composition.
  PresentedCompositionCache composition_cache;
  auto last_composition = CreateValidatedComposition(ordered_layer_ptrs);
  {
    auto last_request = ValidationRequestContext(mock_display,
                                                 ordered_layer_ptrs);
    ASSERT_TRUE(last_request);
    ASSERT_TRUE(composition_cache.SetRequestedContext(std::move(last_request)));
    ASSERT_TRUE(composition_cache.SetValidatedComposition(last_composition));
    ASSERT_TRUE(composition_cache.GetContext().has_value());
  }
  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRef(composition_cache));

  // Validate the display and check whether it was short circuited.
  auto [composition, short_circuited] = planner.ValidateDisplay(&mock_display);
  EXPECT_TRUE(short_circuited);
  EXPECT_EQ(composition, last_composition);
}

TEST(GenericLayerMapperCompositionPlannerTest, ShortCircuitValidatorFailed) {
  bool fail_next_validate = false;
  LayerMapper::MappingValidator test_validator =
      [&fail_next_validate](const std::vector<LayerMapping>& layers) {
        int last_z = -1;
        for (const auto& layer : layers) {
          const auto z = static_cast<int>(layer.layer->GetZOrder());
          EXPECT_TRUE(z > last_z);
          last_z = z;
        }

        if (fail_next_validate) {
          fail_next_validate = false;
          return false;
        }
        return true;
      };

  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ test_validator,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer layer1 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 1920,
                                                           .bottom = 1080},
                                                     /*z_order=*/0,
                                                     CompositionType::kClient);
  HwcLayer layer2 = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 100,
                                                           .top = 100,
                                                           .right = 600,
                                                           .bottom = 600},
                                                     /*z_order=*/1,
                                                     CompositionType::kClient);
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/2,
                                                     CompositionType::kCursor);
  std::vector<const HwcLayer*> ordered_layer_ptrs = {&layer1, &layer2, &cursor};
  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(ordered_layer_ptrs));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  // Set up the composition cache mocking a previous identical composition.
  PresentedCompositionCache composition_cache;
  auto last_composition = CreateValidatedComposition(ordered_layer_ptrs);
  {
    auto last_request = ValidationRequestContext(mock_display,
                                                 ordered_layer_ptrs);
    ASSERT_TRUE(last_request);
    ASSERT_TRUE(composition_cache.SetRequestedContext(std::move(last_request)));
    ASSERT_TRUE(composition_cache.SetValidatedComposition(last_composition));
    ASSERT_TRUE(composition_cache.GetContext().has_value());
  }
  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRef(composition_cache));

  // Move the cursor by 1px to the right. This will still trigger the short
  // circuit.
  HwcLayer::LayerProperties moved_cursor_props;
  moved_cursor_props.display_frame = DstRectInfo{
      .i_rect = IRect{.left = 1, .top = 0, .right = 33, .bottom = 32}};
  cursor.SetLayerProperties(moved_cursor_props);
  fail_next_validate = true;

  // Validate the display and check whether it was short circuited.
  auto [composition, short_circuited] = planner.ValidateDisplay(&mock_display);
  EXPECT_FALSE(short_circuited);
  EXPECT_EQ(composition, last_composition);
}

TEST(GenericLayerMapperCompositionPlannerTest, EmptyLayersDoesNotCrash) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(std::vector<const HwcLayer*>{}));
  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));
  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, short_circuited] = planner.ValidateDisplay(&mock_display);
  EXPECT_FALSE(short_circuited);
  EXPECT_TRUE(composition.composition_types.empty());
  EXPECT_FALSE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     EmptyLayersTestFailFallsBackCleanly) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(std::vector<const HwcLayer*>{}));
  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));
  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::InternalFailure()));

  auto [composition, short_circuited] = planner.ValidateDisplay(&mock_display);
  EXPECT_FALSE(short_circuited);
  EXPECT_TRUE(composition.composition_types.empty());
  EXPECT_EQ(composition.flatten_reason,
            CompositionPlanner::FlattenReason::kValidateFailed);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     DisplayDecorationLayerForcedToClientComposition) {
  GenericLayerMapperCompositionPlanner planner;
  MockCompositorDisplay mock_display;

  HwcLayer decor_layer = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 0, .top = 0, .right = 1920, .bottom = 1080},
                  /*z_order=*/0, CompositionType::kDisplayDecoration);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(std::vector<const HwcLayer*>{&decor_layer}));
  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));
  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, short_circuited] = planner.ValidateDisplay(&mock_display);
  EXPECT_FALSE(short_circuited);
  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::CompositionTypeMap{
                {&decor_layer, CompositionType::kClient}}));
}

TEST(GenericLayerMapperCompositionPlannerTest, HolePunchSandwichedUnderlay) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer
      wallpaper = CompositorTestUtils::CreateLayer(&mock_display,
                                                   IRect{.left = 0,
                                                         .top = 0,
                                                         .right = 1920,
                                                         .bottom = 1080},
                                                   /*z_order=*/0,
                                                   CompositionType::kDevice,
                                                   /*alpha=*/kOpaque);
  HwcLayer
      window_shadow = CompositorTestUtils::CreateLayer(&mock_display,
                                                       IRect{.left = 200,
                                                             .top = 150,
                                                             .right = 1480,
                                                             .bottom = 870},
                                                       /*z_order=*/1,
                                                       CompositionType::kClient,
                                                       /*alpha=*/kOpaque);
  HwcLayer sandwiched_video = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 200, .top = 150, .right = 1480, .bottom = 870},
                  /*z_order=*/2, CompositionType::kDevice,
                  /*alpha=*/kOpaque, DRM_FORMAT_NV12,
                  /*is_active=*/true);
  HwcLayer
      window_decor = CompositorTestUtils::CreateLayer(&mock_display,
                                                      IRect{.left = 200,
                                                            .top = 120,
                                                            .right = 1480,
                                                            .bottom = 150},
                                                      /*z_order=*/3,
                                                      CompositionType::kClient,
                                                      /*alpha=*/kOpaque);
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/4,
                                                     CompositionType::kCursor);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(std::vector<const HwcLayer*>{&wallpaper, &window_shadow,
                                                    &sandwiched_video,
                                                    &window_decor, &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillOnce(Return(false));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&wallpaper, CompositionType::kClient},
                                    {&window_shadow, CompositionType::kClient},
                                    {&sandwiched_video,
                                     CompositionType::kDevice},
                                    {&window_decor, CompositionType::kClient},
                                    {&cursor, CompositionType::kCursor}}));
  EXPECT_EQ(composition.punch_out_layers,
            (std::vector<const HwcLayer*>{&sandwiched_video}));
  EXPECT_TRUE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     UnderlayTakesPrecedenceOverHolePunch) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  // Natural underlay at the bottom is smaller and inactive, so it has a lower
  // hole-punch priority score than |sandwiched_video|, yet UnderlayMapper runs
  // before HolePunchUnderlayMapper and claims the sole overlay plane.
  HwcLayer natural_underlay = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 400, .top = 400, .right = 700, .bottom = 700},
                  /*z_order=*/0, CompositionType::kDevice,
                  /*alpha=*/kOpaque, DRM_FORMAT_NV12,
                  /*is_active=*/false);
  HwcLayer
      wallpaper = CompositorTestUtils::CreateLayer(&mock_display,
                                                   IRect{.left = 0,
                                                         .top = 0,
                                                         .right = 1920,
                                                         .bottom = 1080},
                                                   /*z_order=*/1,
                                                   CompositionType::kClient,
                                                   /*alpha=*/kOpaque);
  HwcLayer sandwiched_video = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 200, .top = 150, .right = 1480, .bottom = 870},
                  /*z_order=*/2, CompositionType::kDevice,
                  /*alpha=*/kOpaque, DRM_FORMAT_NV12,
                  /*is_active=*/true);
  HwcLayer
      window_decor = CompositorTestUtils::CreateLayer(&mock_display,
                                                      IRect{.left = 0,
                                                            .top = 0,
                                                            .right = 1920,
                                                            .bottom = 52},
                                                      /*z_order=*/3,
                                                      CompositionType::kClient,
                                                      /*alpha=*/kOpaque);
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/4,
                                                     CompositionType::kCursor);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(
          Return(std::vector<const HwcLayer*>{&natural_underlay, &wallpaper,
                                              &sandwiched_video, &window_decor,
                                              &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  // 1 plane for client target + 1 plane for a single underlay.
  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(2));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillOnce(Return(false));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&natural_underlay,
                                     CompositionType::kDevice},
                                    {&wallpaper, CompositionType::kClient},
                                    {&sandwiched_video,
                                     CompositionType::kClient},
                                    {&window_decor, CompositionType::kClient},
                                    {&cursor, CompositionType::kCursor}}));
  EXPECT_TRUE(composition.punch_out_layers.empty());
  EXPECT_TRUE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     HolePunchCoexistsWithHotspotUnderlayAndLayerCaching) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer underlayed_hotspot = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 400, .top = 400, .right = 900, .bottom = 900},
                  /*z_order=*/0, CompositionType::kDevice,
                  /*alpha=*/kOpaque, DRM_FORMAT_RGBA8888,
                  /*is_active=*/true);
  HwcLayer
      wallpaper = CompositorTestUtils::CreateLayer(&mock_display,
                                                   IRect{.left = 0,
                                                         .top = 0,
                                                         .right = 1920,
                                                         .bottom = 1080},
                                                   /*z_order=*/1,
                                                   CompositionType::kDevice,
                                                   /*alpha=*/kOpaque);
  HwcLayer
      window_cached = CompositorTestUtils::CreateLayer(&mock_display,
                                                       IRect{.left = 300,
                                                             .top = 300,
                                                             .right = 900,
                                                             .bottom = 900},
                                                       /*z_order=*/2,
                                                       CompositionType::kDevice,
                                                       /*alpha=*/kLayerCached);
  HwcLayer sandwiched_p010 = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 100, .top = 100, .right = 700, .bottom = 500},
                  /*z_order=*/3, CompositionType::kDevice,
                  /*alpha=*/kOpaque, DRM_FORMAT_P010,
                  /*is_active=*/false);
  HwcLayer
      status_bar = CompositorTestUtils::CreateLayer(&mock_display,
                                                    IRect{.left = 0,
                                                          .top = 0,
                                                          .right = 1920,
                                                          .bottom = 52},
                                                    /*z_order=*/4,
                                                    CompositionType::kClient,
                                                    /*alpha=*/kOpaque);
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/5,
                                                     CompositionType::kCursor);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(
          Return(std::vector<const HwcLayer*>{&underlayed_hotspot, &wallpaper,
                                              &window_cached, &sandwiched_p010,
                                              &status_bar, &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  // 1 plane for hotspot underlay + 1 plane for hole-punched P010 + 1 plane for
  // client target; kDeviceOccluded does not consume a plane.
  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(3));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillOnce(Return(false));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&underlayed_hotspot,
                                     CompositionType::kDevice},
                                    {&wallpaper, CompositionType::kClient},
                                    {&window_cached,
                                     CompositionType::kDeviceOccluded},
                                    {&sandwiched_p010,
                                     CompositionType::kDevice},
                                    {&status_bar, CompositionType::kClient},
                                    {&cursor, CompositionType::kCursor}}));
  EXPECT_EQ(composition.punch_out_layers,
            (std::vector<const HwcLayer*>{&sandwiched_p010}));
  EXPECT_TRUE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     HolePunchCandidateAboveClientLayersNotPunchedOut) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  HwcLayer
      bottom_client = CompositorTestUtils::CreateLayer(&mock_display,
                                                       IRect{.left = 0,
                                                             .top = 0,
                                                             .right = 1920,
                                                             .bottom = 1080},
                                                       /*z_order=*/0,
                                                       CompositionType::kClient,
                                                       /*alpha=*/kOpaque);
  HwcLayer sandwiched_video = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 200, .top = 150, .right = 1480, .bottom = 870},
                  /*z_order=*/1, CompositionType::kDevice,
                  /*alpha=*/kOpaque, DRM_FORMAT_NV12,
                  /*is_active=*/true);
  HwcLayer
      top_client = CompositorTestUtils::CreateLayer(&mock_display,
                                                    IRect{.left = 200,
                                                          .top = 120,
                                                          .right = 1480,
                                                          .bottom = 150},
                                                    /*z_order=*/2,
                                                    CompositionType::kClient,
                                                    /*alpha=*/kOpaque);
  // Promoted by HolePunchUnderlayMapper, but sits above all client-composited
  // layers so it can stay kDevice as a regular overlay without hole punching.
  HwcLayer top_opaque_overlay = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 1500,
                        .top = 800,
                        .right = 1850,
                        .bottom = 1020},
                  /*z_order=*/3, CompositionType::kDevice,
                  /*alpha=*/kOpaque, DRM_FORMAT_ABGR8888,
                  /*is_active=*/true);
  top_opaque_overlay.SetLayerProperties({.blend_mode = BufferBlendMode::kNone});
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/4,
                                                     CompositionType::kCursor);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(
          Return(std::vector<const HwcLayer*>{&bottom_client, &sandwiched_video,
                                              &top_client, &top_opaque_overlay,
                                              &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(4));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillOnce(Return(false));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&bottom_client, CompositionType::kClient},
                                    {&sandwiched_video,
                                     CompositionType::kDevice},
                                    {&top_client, CompositionType::kClient},
                                    {&top_opaque_overlay,
                                     CompositionType::kDevice},
                                    {&cursor, CompositionType::kCursor}}));
  EXPECT_EQ(composition.punch_out_layers,
            (std::vector<const HwcLayer*>{&sandwiched_video}));
  EXPECT_TRUE(composition.cursor_plane_validated);
}

TEST(GenericLayerMapperCompositionPlannerTest,
     HolePunchRevertedWhenLeftoverMapperEliminatesClientComposition) {
  GenericLayerMapperCompositionPlanner
      planner(/*backend_validator*/ nullptr,
              /*enable_client_target_hole_punch*/ true);
  MockCompositorDisplay mock_display;

  // |opaque_bottom| is promoted by HolePunchUnderlayMapper while
  // |non_opaque_top| is still unmapped, then LeftoverLayerMapper promotes
  // |non_opaque_top| to kDevice so no client composition remains.
  HwcLayer
      opaque_bottom = CompositorTestUtils::CreateLayer(&mock_display,
                                                       IRect{.left = 0,
                                                             .top = 0,
                                                             .right = 1920,
                                                             .bottom = 1080},
                                                       /*z_order=*/0,
                                                       CompositionType::kDevice,
                                                       /*alpha=*/kOpaque,
                                                       DRM_FORMAT_XRGB8888,
                                                       /*is_active=*/true);
  HwcLayer non_opaque_top = CompositorTestUtils::
      CreateLayer(&mock_display,
                  IRect{.left = 0, .top = 0, .right = 1920, .bottom = 52},
                  /*z_order=*/1, CompositionType::kDevice,
                  /*alpha=*/kOpaque, DRM_FORMAT_RGBA8888);
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/2,
                                                     CompositionType::kCursor);

  EXPECT_CALL(mock_display, GetOrderLayersByZPos())
      .WillOnce(Return(std::vector<const HwcLayer*>{&opaque_bottom,
                                                    &non_opaque_top, &cursor}));

  EXPECT_CALL(mock_display, GetLastPresentedComposition())
      .WillRepeatedly(ReturnRefOfCopy(PresentedCompositionCache()));

  EXPECT_CALL(mock_display, GetFlatCon()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(mock_display, CtmByGpu()).WillRepeatedly(Return(false));
  EXPECT_CALL(mock_display, ForcedScalingWithGpu())
      .WillRepeatedly(Return(false));

  FakeDrmDevice device;
  std::shared_ptr<FakeDrmPlane>
      cursor_plane = std::make_shared<FakeDrmPlane>(device,
                                                    DRM_PLANE_TYPE_CURSOR,
                                                    /*is_valid=*/true);

  EXPECT_CALL(mock_display, GetNumAvailablePlanes()).WillRepeatedly(Return(2));
  EXPECT_CALL(mock_display, GetCursorPlane())
      .WillRepeatedly(Return(cursor_plane->BindPipeline(nullptr)));
  EXPECT_CALL(mock_display, GetColorTransformMatrix())
      .WillRepeatedly(Return(kIdentityCtm));
  EXPECT_CALL(mock_display, CursorPlaneNeedsColorPipeline(_))
      .WillOnce(Return(false));

  EXPECT_CALL(mock_display, TestComposition(_))
      .WillRepeatedly(Return(CommitStatus::Success()));

  auto [composition, _] = planner.ValidateDisplay(&mock_display);

  EXPECT_EQ(composition.composition_types,
            (CompositionPlanner::
                 CompositionTypeMap{{&opaque_bottom, CompositionType::kDevice},
                                    {&non_opaque_top, CompositionType::kDevice},
                                    {&cursor, CompositionType::kCursor}}));
  EXPECT_TRUE(composition.punch_out_layers.empty());
  EXPECT_TRUE(composition.cursor_plane_validated);
}
}  // namespace android::drm_hwcomposer

// NOLINTEND(readability-magic-numbers)
