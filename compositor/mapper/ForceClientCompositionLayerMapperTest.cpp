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

#include <vector>

#include "compositor/CompositorTestUtils.h"
#include "compositor/LayerData.h"
#include "compositor/mapper/ForceClientCompositionLayerMapper.h"
#include "compositor/mapper/LayerMapper.h"
#include "hwc/HwcLayer.h"

namespace android::drm_hwcomposer {
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::Field;

TEST(ForceClientCompositionLayerMapperTest, Force) {
  ForceClientCompositionLayerMapper mapper;

  MockCompositorDisplay mock_display;
  HwcLayer
      non_cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                    IRect{.left = 0,
                                                          .top = 0,
                                                          .right = 1920,
                                                          .bottom = 1080},
                                                    /*z_order=*/1,
                                                    CompositionType::kDevice);
  HwcLayer
      hole_punch = CompositorTestUtils::CreateLayer(&mock_display,
                                                    IRect{.left = 0,
                                                          .top = 0,
                                                          .right = 1920,
                                                          .bottom = 1080},
                                                    /*z_order=*/1,
                                                    CompositionType::kDevice);
  HwcLayer client = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 1920,
                                                           .bottom = 1080},
                                                     /*z_order=*/1,
                                                     CompositionType::kClient);
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/4,
                                                     CompositionType::kCursor);

  std::vector<LayerMapping> mappings = {{&non_cursor, CompositionType::kInvalid,
                                         /*is_hole_punch_candidate*/ false},
                                        {&hole_punch, CompositionType::kDevice,
                                         /*is_hole_punch_candidate*/ true},
                                        {&client, CompositionType::kClient,
                                         /*is_hole_punch_candidate*/ false},
                                        {&cursor, CompositionType::kInvalid,
                                         /*is_hole_punch_candidate*/ false}};

  std::vector<LayerMapping>
      result = mapper.AssignLayers(mappings,
                                   [](const std::vector<LayerMapping>&) {
                                     return true;
                                   });

  EXPECT_THAT(result,
              ElementsAre(AllOf(Field(&LayerMapping::layer, &non_cursor),
                                Field(&LayerMapping::composition_type,
                                      CompositionType::kClient)),
                          AllOf(Field(&LayerMapping::layer, &hole_punch),
                                Field(&LayerMapping::composition_type,
                                      CompositionType::kClient),
                                Field(&LayerMapping::is_hole_punch_candidate,
                                      false)),
                          AllOf(Field(&LayerMapping::layer, &client),
                                Field(&LayerMapping::composition_type,
                                      CompositionType::kClient)),

                          AllOf(Field(&LayerMapping::layer, &cursor),
                                Field(&LayerMapping::composition_type,
                                      CompositionType::kClient))));
}

TEST(ForceClientCompositionLayerMapperTest, NegativeValidatorNoEffect) {
  ForceClientCompositionLayerMapper mapper;

  MockCompositorDisplay mock_display;
  HwcLayer
      non_cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                    IRect{.left = 0,
                                                          .top = 0,
                                                          .right = 1920,
                                                          .bottom = 1080},
                                                    /*z_order=*/1,
                                                    CompositionType::kDevice);
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display,
                                                     IRect{.left = 0,
                                                           .top = 0,
                                                           .right = 32,
                                                           .bottom = 32},
                                                     /*z_order=*/4,
                                                     CompositionType::kCursor);

  std::vector<LayerMapping> mappings = {{&non_cursor,
                                         CompositionType::kInvalid},
                                        {&cursor, CompositionType::kInvalid}};

  std::vector<LayerMapping>
      result = mapper.AssignLayers(mappings,
                                   [](const std::vector<LayerMapping>&) {
                                     return false;
                                   });

  EXPECT_THAT(result,
              ElementsAre(AllOf(Field(&LayerMapping::layer, &non_cursor),
                                Field(&LayerMapping::composition_type,
                                      CompositionType::kClient)),
                          AllOf(Field(&LayerMapping::layer, &cursor),
                                Field(&LayerMapping::composition_type,
                                      CompositionType::kClient))));
}
}  // namespace android::drm_hwcomposer

// NOLINTEND(readability-magic-numbers)
