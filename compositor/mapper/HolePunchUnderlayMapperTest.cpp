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

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "bufferinfo/BufferInfo.h"
#include "compositor/CompositorTestUtils.h"
#include "compositor/LayerData.h"
#include "compositor/mapper/HolePunchUnderlayMapper.h"
#include "compositor/mapper/LayerMapper.h"
#include "hwc/HwcLayer.h"

namespace android::drm_hwcomposer {
namespace {

using ::testing::AllOf;
using ::testing::AnyNumber;
using ::testing::ElementsAre;
using ::testing::Field;
using ::testing::IsEmpty;
using ::testing::Return;

#ifndef DRM_FORMAT_P010
#define DRM_FORMAT_P010 fourcc_code('P', '0', '1', '0')
#endif

constexpr float kOpaque = 1.0F;
constexpr float kTranslucent = 0.5F;
constexpr float kLayerCached = 0.0F;

constexpr IRect kFullScreenRect{.left = 0,
                                .top = 0,
                                .right = 1920,
                                .bottom = 1080};
constexpr IRect kWindowedVideoRect{.left = 200,
                                   .top = 150,
                                   .right = 1480,
                                   .bottom = 870};
constexpr IRect kCursorRect{.left = 0, .top = 0, .right = 32, .bottom = 32};

constexpr std::pair<uint32_t, uint32_t> kFHDScreenSize = {1920, 1080};

struct FormatTestParam {
  uint32_t format;
  const char* name;
};

bool TrueValidator(const std::vector<LayerMapping>& /*layers*/) {
  return true;
}

bool FalseValidator(const std::vector<LayerMapping>& /*layers*/) {
  return false;
}

size_t CountDeviceLayers(const std::vector<LayerMapping>& layers) {
  return static_cast<size_t>(
      std::count_if(layers.begin(), layers.end(), [](const LayerMapping& m) {
        return m.composition_type == CompositionType::kDevice;
      }));
}

LayerMapper::MappingValidator MaxDeviceLayersValidator(
    size_t max_device_layers) {
  return [max_device_layers](const std::vector<LayerMapping>& layers) {
    return CountDeviceLayers(layers) <= max_device_layers;
  };
}

auto MatchesLayerMapping(const HwcLayer* layer,
                         CompositionType composition_type,
                         bool is_hole_punch_candidate) {
  return AllOf(Field(&LayerMapping::layer, layer),
               Field(&LayerMapping::composition_type, composition_type),
               Field(&LayerMapping::is_hole_punch_candidate,
                     is_hole_punch_candidate));
}

HwcLayer CreateBufferLayer(
    ICompositorDisplay* display, IRect dest_ltrb, uint32_t z_order,
    CompositionType sf_type, uint32_t format, float alpha = kOpaque,
    std::optional<BufferBlendMode> blend_mode = std::nullopt,
    bool is_active = true) {
  HwcLayer layer = CompositorTestUtils::CreateLayer(display, dest_ltrb, z_order,
                                                    sf_type, alpha, format,
                                                    is_active);
  if (blend_mode.has_value()) {
    layer.SetLayerProperties({.blend_mode = blend_mode});
  }
  return layer;
}
}  // namespace

TEST(HolePunchUnderlayMapperTest, EmptyLayers) {
  HolePunchUnderlayMapper mapper;
  std::vector<LayerMapping> result = mapper.AssignLayers({}, &TrueValidator);
  EXPECT_THAT(result, IsEmpty());
}

class HolePunchUnderlayMapperOpaqueFormatTest
    : public testing::TestWithParam<FormatTestParam> {};

/*
    |sandwiched_opaque|, a layer with opaque buffer format, is hole punched.

    Target | layer_name         |  before  |  after
    -------|--------------------|----------|----------
           | cursor             |  CLIENT  |  CLIENT
           | window_decor       |  CLIENT  |  CLIENT
    -----> | sandwiched_opaque  |  INVALID |  DEVICE
           | bottom_shadow      |  CLIENT  |  CLIENT
*/
TEST_P(HolePunchUnderlayMapperOpaqueFormatTest,
       SandwichedOpaqueFormatLayerIsPromoted) {
  HolePunchUnderlayMapper mapper;
  MockCompositorDisplay mock_display;

  HwcLayer
      bottom_shadow = CompositorTestUtils::CreateLayer(&mock_display,
                                                       kFullScreenRect,
                                                       /*z_order=*/1,
                                                       CompositionType::kClient,
                                                       kOpaque,
                                                       DRM_FORMAT_RGBA8888);
  HwcLayer sandwiched_opaque = CompositorTestUtils::
      CreateLayer(&mock_display, kWindowedVideoRect, /*z_order=*/2,
                  CompositionType::kDevice, kOpaque, GetParam().format,
                  /*is_active=*/true);
  HwcLayer
      window_decor = CompositorTestUtils::CreateLayer(&mock_display,
                                                      kFullScreenRect,
                                                      /*z_order=*/3,
                                                      CompositionType::kClient,
                                                      kOpaque,
                                                      DRM_FORMAT_RGBA8888);
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display, kCursorRect,
                                                     /*z_order=*/4,
                                                     CompositionType::kCursor,
                                                     kOpaque,
                                                     DRM_FORMAT_RGBA8888);

  std::vector<LayerMapping> mappings = {
      {&bottom_shadow, CompositionType::kClient},
      {&sandwiched_opaque, CompositionType::kInvalid},
      {&window_decor, CompositionType::kClient},
      {&cursor, CompositionType::kCursor},
  };

  std::vector<LayerMapping> result = mapper.AssignLayers(mappings,
                                                         &TrueValidator);

  EXPECT_THAT(result,
              ElementsAre(MatchesLayerMapping(&bottom_shadow,
                                              CompositionType::kClient, false),
                          MatchesLayerMapping(&sandwiched_opaque,
                                              CompositionType::kDevice, true),
                          MatchesLayerMapping(&window_decor,
                                              CompositionType::kClient, false),
                          MatchesLayerMapping(&cursor, CompositionType::kCursor,
                                              false)));
}

INSTANTIATE_TEST_SUITE_P(
    OpaqueFormats, HolePunchUnderlayMapperOpaqueFormatTest,
    testing::Values(FormatTestParam{DRM_FORMAT_NV12, "NV12"},
                    FormatTestParam{DRM_FORMAT_P010, "P010"},
                    FormatTestParam{DRM_FORMAT_XRGB8888, "XRGB8888"},
                    FormatTestParam{DRM_FORMAT_RGBX8888, "RGBX8888"},
                    FormatTestParam{DRM_FORMAT_XBGR2101010, "XBGR2101010"}),
    [](const testing::TestParamInfo<FormatTestParam>& info) {
      return std::string(info.param.name);
    });

/*
    |opaque_abgr|'s buffer has an alpha channel, but It's blend mode implies
    layer's opaqueness and is hole punched.

    Target | layer_name         |  before  |  after
    -------|--------------------|----------|----------
           | top_client         |  CLIENT  |  CLIENT
    -----> | opaque_abgr        |  INVALID |  DEVICE
           | bottom_client      |  CLIENT  |  CLIENT
*/
TEST(HolePunchUnderlayMapperTest, AlphaFormatWithBlendModeNoneIsPromoted) {
  HolePunchUnderlayMapper mapper;
  MockCompositorDisplay mock_display;

  HwcLayer bottom_client = CompositorTestUtils::
      CreateLayer(&mock_display, kFullScreenRect, /*z_order=*/1,
                  CompositionType::kClient);
  HwcLayer opaque_abgr = CreateBufferLayer(&mock_display, kWindowedVideoRect,
                                           /*z_order=*/2,
                                           CompositionType::kDevice,
                                           DRM_FORMAT_ABGR8888, kOpaque,
                                           BufferBlendMode::kNone,
                                           /*is_active=*/true);
  HwcLayer
      top_client = CompositorTestUtils::CreateLayer(&mock_display,
                                                    kFullScreenRect,
                                                    /*z_order=*/3,
                                                    CompositionType::kClient);

  std::vector<LayerMapping> mappings = {
      {&bottom_client, CompositionType::kClient},
      {&opaque_abgr, CompositionType::kInvalid},
      {&top_client, CompositionType::kClient},
  };

  std::vector<LayerMapping> result = mapper.AssignLayers(mappings,
                                                         &TrueValidator);

  EXPECT_THAT(result,
              ElementsAre(MatchesLayerMapping(&bottom_client,
                                              CompositionType::kClient, false),
                          MatchesLayerMapping(&opaque_abgr,
                                              CompositionType::kDevice, true),
                          MatchesLayerMapping(&top_client,
                                              CompositionType::kClient,
                                              false)));
}

/*
   All the |*_blend| layers have buffers with alpha channel and we can't infer
   opacity from the blend mode. So none of them are hole punched.

    Target | layer_name         |  before  |  after
    -------|--------------------|----------|----------
    -----> | undefined_blend    |  INVALID |  INVALID
    -----> | premult_blend      |  INVALID |  INVALID
    -----> | coverage_blend     |  INVALID |  INVALID
           | bottom_client      |  CLIENT  |  CLIENT
*/
TEST(HolePunchUnderlayMapperTest, AlphaFormatsRequiringBlendingNotPromoted) {
  HolePunchUnderlayMapper mapper;
  MockCompositorDisplay mock_display;

  HwcLayer bottom_client = CompositorTestUtils::
      CreateLayer(&mock_display, kFullScreenRect, /*z_order=*/1,
                  CompositionType::kClient);
  HwcLayer undefined_blend = CreateBufferLayer(&mock_display, kFullScreenRect,
                                               /*z_order=*/2,
                                               CompositionType::kDevice,
                                               DRM_FORMAT_ABGR8888, kOpaque,
                                               BufferBlendMode::kUndefined,
                                               /*is_active=*/true);
  HwcLayer premult_blend = CreateBufferLayer(&mock_display, kFullScreenRect,
                                             /*z_order=*/3,
                                             CompositionType::kDevice,
                                             DRM_FORMAT_RGBA8888, kOpaque,
                                             BufferBlendMode::kPreMult,
                                             /*is_active=*/true);
  HwcLayer coverage_blend = CreateBufferLayer(&mock_display, kFullScreenRect,
                                              /*z_order=*/4,
                                              CompositionType::kDevice,
                                              DRM_FORMAT_BGRA8888, kOpaque,
                                              BufferBlendMode::kCoverage,
                                              /*is_active=*/true);

  std::vector<LayerMapping> mappings = {
      {&bottom_client, CompositionType::kClient},
      {&undefined_blend, CompositionType::kInvalid},
      {&premult_blend, CompositionType::kInvalid},
      {&coverage_blend, CompositionType::kInvalid},
  };

  std::vector<LayerMapping> result = mapper.AssignLayers(mappings,
                                                         &TrueValidator);

  EXPECT_THAT(result,
              ElementsAre(MatchesLayerMapping(&bottom_client,
                                              CompositionType::kClient, false),
                          MatchesLayerMapping(&undefined_blend,
                                              CompositionType::kInvalid, false),
                          MatchesLayerMapping(&premult_blend,
                                              CompositionType::kInvalid, false),
                          MatchesLayerMapping(&coverage_blend,
                                              CompositionType::kInvalid,
                                              false)));
}

// All layers above |bottom_client| can be considered opaque, except they all
// have layer-level alpha below what is considered fully opaque. Therefore no
// layers are hole punched.
TEST(HolePunchUnderlayMapperTest, NonOpaquePlaneAlphaNotPromoted) {
  HolePunchUnderlayMapper mapper;
  MockCompositorDisplay mock_display;

  HwcLayer bottom_client = CompositorTestUtils::
      CreateLayer(&mock_display, kFullScreenRect, /*z_order=*/1,
                  CompositionType::kClient);
  HwcLayer translucent_nv12 = CreateBufferLayer(&mock_display,
                                                kWindowedVideoRect,
                                                /*z_order=*/2,
                                                CompositionType::kDevice,
                                                DRM_FORMAT_NV12, kTranslucent,
                                                BufferBlendMode::kNone,
                                                /*is_active=*/true);
  HwcLayer translucent_rgba_none = CreateBufferLayer(&mock_display,
                                                     kWindowedVideoRect,
                                                     /*z_order=*/3,
                                                     CompositionType::kDevice,
                                                     DRM_FORMAT_RGBA8888,
                                                     kTranslucent,
                                                     BufferBlendMode::kNone,
                                                     /*is_active=*/true);
  HwcLayer cached_zero_alpha = CreateBufferLayer(&mock_display, kFullScreenRect,
                                                 /*z_order=*/4,
                                                 CompositionType::kDevice,
                                                 DRM_FORMAT_NV12, kLayerCached,
                                                 BufferBlendMode::kNone,
                                                 /*is_active=*/true);

  std::vector<LayerMapping> mappings = {
      {&bottom_client, CompositionType::kClient},
      {&translucent_nv12, CompositionType::kInvalid},
      {&translucent_rgba_none, CompositionType::kInvalid},
      {&cached_zero_alpha, CompositionType::kInvalid},
  };

  std::vector<LayerMapping> result = mapper.AssignLayers(mappings,
                                                         &TrueValidator);

  EXPECT_THAT(result,
              ElementsAre(MatchesLayerMapping(&bottom_client,
                                              CompositionType::kClient, false),
                          MatchesLayerMapping(&translucent_nv12,
                                              CompositionType::kInvalid, false),
                          MatchesLayerMapping(&translucent_rgba_none,
                                              CompositionType::kInvalid, false),
                          MatchesLayerMapping(&cached_zero_alpha,
                                              CompositionType::kInvalid,
                                              false)));
}

// |no_buffer_layer| lacks a buffer which makes it ineligible for hole punching.
TEST(HolePunchUnderlayMapperTest, LayerWithoutBufferNotPromoted) {
  HolePunchUnderlayMapper mapper;
  MockCompositorDisplay mock_display;

  HwcLayer bottom_client = CompositorTestUtils::
      CreateLayer(&mock_display, kFullScreenRect, /*z_order=*/1,
                  CompositionType::kClient);
  HwcLayer no_buffer_layer(&mock_display);
  no_buffer_layer.SetLayerProperties({
      .blend_mode = BufferBlendMode::kNone,
      .composition_type = CompositionType::kDevice,
      .display_frame = DstRectInfo{.i_rect = kFullScreenRect},
      .alpha = kOpaque,
      .z_order = 2,
  });

  std::vector<LayerMapping> mappings = {
      {&bottom_client, CompositionType::kClient},
      {&no_buffer_layer, CompositionType::kInvalid},
  };

  std::vector<LayerMapping> result = mapper.AssignLayers(mappings,
                                                         &TrueValidator);

  EXPECT_THAT(result,
              ElementsAre(MatchesLayerMapping(&bottom_client,
                                              CompositionType::kClient, false),
                          MatchesLayerMapping(&no_buffer_layer,
                                              CompositionType::kInvalid,
                                              false)));
}

// Layers marked for CLIENT, CURSOR, and SOLID_COLOR composition by SF must be
// respected and not hole punched.
TEST(HolePunchUnderlayMapperTest, RespectsNonDeviceSfCompositionTypes) {
  HolePunchUnderlayMapper mapper;
  MockCompositorDisplay mock_display;

  // Rounded-corner or SF-forced client layer must not be promoted even if its
  // buffer is opaque.
  HwcLayer sf_client = CreateBufferLayer(&mock_display, kWindowedVideoRect,
                                         /*z_order=*/1,
                                         CompositionType::kClient,
                                         DRM_FORMAT_NV12, kOpaque,
                                         BufferBlendMode::kNone,
                                         /*is_active=*/true);
  HwcLayer sf_solid_color(&mock_display);
  sf_solid_color.SetLayerProperties({
      .composition_type = CompositionType::kSolidColor,
      .display_frame = DstRectInfo{.i_rect = kFullScreenRect},
      .solid_color = SolidColor{.r = 0.0F, .g = 0.0F, .b = 0.0F, .a = kOpaque},
      .alpha = kOpaque,
      .z_order = 2,
  });
  HwcLayer
      sf_device_occluded = CreateBufferLayer(&mock_display, kFullScreenRect,
                                             /*z_order=*/3,
                                             CompositionType::kDeviceOccluded,
                                             DRM_FORMAT_NV12, kOpaque,
                                             BufferBlendMode::kNone,
                                             /*is_active=*/true);
  HwcLayer sf_cursor = CreateBufferLayer(&mock_display, kCursorRect,
                                         /*z_order=*/4,
                                         CompositionType::kCursor,
                                         DRM_FORMAT_XRGB8888, kOpaque,
                                         BufferBlendMode::kNone,
                                         /*is_active=*/true);

  std::vector<LayerMapping> mappings = {
      {&sf_client, CompositionType::kInvalid},
      {&sf_solid_color, CompositionType::kInvalid},
      {&sf_device_occluded, CompositionType::kInvalid},
      {&sf_cursor, CompositionType::kInvalid},
  };

  std::vector<LayerMapping> result = mapper.AssignLayers(mappings,
                                                         &TrueValidator);

  EXPECT_THAT(result,
              ElementsAre(MatchesLayerMapping(&sf_client,
                                              CompositionType::kInvalid, false),
                          MatchesLayerMapping(&sf_solid_color,
                                              CompositionType::kInvalid, false),
                          MatchesLayerMapping(&sf_device_occluded,
                                              CompositionType::kInvalid, false),
                          MatchesLayerMapping(&sf_cursor,
                                              CompositionType::kInvalid,
                                              false)));
}

// Hole punch mapper should not override existing mapings.
TEST(HolePunchUnderlayMapperTest, RespectsPreAssignedMappings) {
  HolePunchUnderlayMapper mapper;
  MockCompositorDisplay mock_display;

  // Layer forced to kClient by HWC (e.g., CTM or GPU scaling requirement).
  HwcLayer hwc_forced_client = CreateBufferLayer(&mock_display,
                                                 kWindowedVideoRect,
                                                 /*z_order=*/1,
                                                 CompositionType::kDevice,
                                                 DRM_FORMAT_NV12, kOpaque,
                                                 BufferBlendMode::kNone,
                                                 /*is_active=*/true);
  // Already promoted by another mapper (not a CLEAR_CLIENT_TARGET
  // hole punch candidate).
  HwcLayer already_device = CreateBufferLayer(&mock_display, kFullScreenRect,
                                              /*z_order=*/2,
                                              CompositionType::kDevice,
                                              DRM_FORMAT_NV12, kOpaque,
                                              BufferBlendMode::kNone,
                                              /*is_active=*/true);
  // Layer marked kDeviceOccluded by LayerCachingMapper.
  HwcLayer cached_occluded = CreateBufferLayer(&mock_display, kFullScreenRect,
                                               /*z_order=*/3,
                                               CompositionType::kDevice,
                                               DRM_FORMAT_NV12, kOpaque,
                                               BufferBlendMode::kNone,
                                               /*is_active=*/false);
  // Unassigned sandwiched opaque layer that HolePunchUnderlayMapper should
  // promote.
  HwcLayer sandwiched_hdr_video = CreateBufferLayer(&mock_display,
                                                    kWindowedVideoRect,
                                                    /*z_order=*/4,
                                                    CompositionType::kDevice,
                                                    DRM_FORMAT_P010, kOpaque,
                                                    BufferBlendMode::kNone,
                                                    /*is_active=*/true);
  HwcLayer
      top_client = CompositorTestUtils::CreateLayer(&mock_display,
                                                    kFullScreenRect,
                                                    /*z_order=*/5,
                                                    CompositionType::kClient);

  std::vector<LayerMapping> mappings = {
      {&hwc_forced_client, CompositionType::kClient, false},
      {&already_device, CompositionType::kDevice, false},
      {&cached_occluded, CompositionType::kDeviceOccluded, false},
      {&sandwiched_hdr_video, CompositionType::kInvalid, false},
      {&top_client, CompositionType::kClient, false},
  };

  std::vector<LayerMapping> result = mapper.AssignLayers(mappings,
                                                         &TrueValidator);

  EXPECT_THAT(result,
              ElementsAre(MatchesLayerMapping(&hwc_forced_client,
                                              CompositionType::kClient, false),
                          MatchesLayerMapping(&already_device,
                                              CompositionType::kDevice, false),
                          MatchesLayerMapping(&cached_occluded,
                                              CompositionType::kDeviceOccluded,
                                              false),
                          MatchesLayerMapping(&sandwiched_hdr_video,
                                              CompositionType::kDevice, true),
                          MatchesLayerMapping(&top_client,
                                              CompositionType::kClient,
                                              false)));
}

TEST(HolePunchUnderlayMapperTest,
     PromotesMultipleCandidatesIncludingInactiveAndPreservesInputOrder) {
  HolePunchUnderlayMapper mapper;
  MockCompositorDisplay mock_display;

  HwcLayer client_bottom = CompositorTestUtils::
      CreateLayer(&mock_display, kFullScreenRect, /*z_order=*/1,
                  CompositionType::kClient);
  HwcLayer small_active = CreateBufferLayer(&mock_display,
                                            IRect{.left = 0,
                                                  .top = 0,
                                                  .right = 320,
                                                  .bottom = 180},
                                            /*z_order=*/2,
                                            CompositionType::kDevice,
                                            DRM_FORMAT_NV12, kOpaque,
                                            BufferBlendMode::kNone,
                                            /*is_active=*/true);
  HwcLayer
      client_mid = CompositorTestUtils::CreateLayer(&mock_display,
                                                    kFullScreenRect,
                                                    /*z_order=*/3,
                                                    CompositionType::kClient);
  HwcLayer large_active = CreateBufferLayer(&mock_display,
                                            IRect{.left = 0,
                                                  .top = 0,
                                                  .right = 1280,
                                                  .bottom = 720},
                                            /*z_order=*/4,
                                            CompositionType::kDevice,
                                            DRM_FORMAT_ABGR8888, kOpaque,
                                            BufferBlendMode::kNone,
                                            /*is_active=*/true);
  HwcLayer inactive_opaque = CreateBufferLayer(&mock_display,
                                               IRect{.left = 0,
                                                     .top = 0,
                                                     .right = 640,
                                                     .bottom = 360},
                                               /*z_order=*/5,
                                               CompositionType::kDevice,
                                               DRM_FORMAT_XRGB8888, kOpaque,
                                               BufferBlendMode::kNone,
                                               /*is_active=*/false);
  HwcLayer cursor = CompositorTestUtils::CreateLayer(&mock_display, kCursorRect,
                                                     /*z_order=*/6,
                                                     CompositionType::kCursor);

  std::vector<LayerMapping> mappings = {
      {&client_bottom, CompositionType::kClient},
      {&small_active, CompositionType::kInvalid},
      {&client_mid, CompositionType::kClient},
      {&large_active, CompositionType::kInvalid},
      {&inactive_opaque, CompositionType::kInvalid},
      {&cursor, CompositionType::kCursor},
  };

  std::vector<LayerMapping> result = mapper.AssignLayers(mappings,
                                                         &TrueValidator);

  EXPECT_THAT(result,
              ElementsAre(MatchesLayerMapping(&client_bottom,
                                              CompositionType::kClient, false),
                          MatchesLayerMapping(&small_active,
                                              CompositionType::kDevice, true),
                          MatchesLayerMapping(&client_mid,
                                              CompositionType::kClient, false),
                          MatchesLayerMapping(&large_active,
                                              CompositionType::kDevice, true),
                          MatchesLayerMapping(&inactive_opaque,
                                              CompositionType::kDevice, true),
                          MatchesLayerMapping(&cursor, CompositionType::kCursor,
                                              false)));
}

TEST(HolePunchUnderlayMapperTest, ValidatorRejectionLeavesLayersUnmodified) {
  HolePunchUnderlayMapper mapper;
  MockCompositorDisplay mock_display;

  HwcLayer candidate = CreateBufferLayer(&mock_display, kWindowedVideoRect,
                                         /*z_order=*/1,
                                         CompositionType::kDevice,
                                         DRM_FORMAT_NV12, kOpaque,
                                         BufferBlendMode::kNone,
                                         /*is_active=*/true);
  HwcLayer
      top_client = CompositorTestUtils::CreateLayer(&mock_display,
                                                    kFullScreenRect,
                                                    /*z_order=*/2,
                                                    CompositionType::kClient);

  std::vector<LayerMapping> mappings = {
      {&candidate, CompositionType::kInvalid},
      {&top_client, CompositionType::kClient},
  };

  std::vector<LayerMapping> result = mapper.AssignLayers(mappings,
                                                         &FalseValidator);

  EXPECT_THAT(result,
              ElementsAre(MatchesLayerMapping(&candidate,
                                              CompositionType::kInvalid, false),
                          MatchesLayerMapping(&top_client,
                                              CompositionType::kClient,
                                              false)));
}

TEST(HolePunchUnderlayMapperTest,
     ValidatorReceivesProposedDeviceMappingWhenZeroOverlayPlanesAvailable) {
  HolePunchUnderlayMapper mapper;
  MockCompositorDisplay mock_display;

  // Simulates a single-plane display (e.g. primary plane occupied by client
  // target), so zero kDevice layers fit in the validator's plane budget.
  HwcLayer candidate = CreateBufferLayer(&mock_display, kWindowedVideoRect,
                                         /*z_order=*/1,
                                         CompositionType::kDevice,
                                         DRM_FORMAT_NV12, kOpaque,
                                         BufferBlendMode::kNone,
                                         /*is_active=*/true);
  HwcLayer
      top_client = CompositorTestUtils::CreateLayer(&mock_display,
                                                    kFullScreenRect,
                                                    /*z_order=*/2,
                                                    CompositionType::kClient);

  std::vector<LayerMapping> mappings = {
      {&candidate, CompositionType::kInvalid},
      {&top_client, CompositionType::kClient},
  };

  std::vector<LayerMapping>
      result = mapper.AssignLayers(mappings, MaxDeviceLayersValidator(0));

  EXPECT_THAT(result,
              ElementsAre(MatchesLayerMapping(&candidate,
                                              CompositionType::kInvalid, false),
                          MatchesLayerMapping(&top_client,
                                              CompositionType::kClient,
                                              false)));
}

// All layers have the same FPS but sizewise |large_active| > |medium_active| >
// |small_active|. So |large_active| is prioritized for hole punching when
// there's one plane remaining.
TEST(HolePunchUnderlayMapperTest, PrioritizesLargerAreaAtSameFps) {
  HolePunchUnderlayMapper mapper;
  MockCompositorDisplay mock_display;

  HwcLayer small_active = CreateBufferLayer(&mock_display,
                                            IRect{.left = 0,
                                                  .top = 0,
                                                  .right = 320,
                                                  .bottom = 180},
                                            /*z_order=*/1,
                                            CompositionType::kDevice,
                                            DRM_FORMAT_NV12, kOpaque,
                                            BufferBlendMode::kNone,
                                            /*is_active=*/true);
  HwcLayer large_active = CreateBufferLayer(&mock_display,
                                            IRect{.left = 0,
                                                  .top = 0,
                                                  .right = 1280,
                                                  .bottom = 720},
                                            /*z_order=*/2,
                                            CompositionType::kDevice,
                                            DRM_FORMAT_NV12, kOpaque,
                                            BufferBlendMode::kNone,
                                            /*is_active=*/true);
  HwcLayer medium_active = CreateBufferLayer(&mock_display,
                                             IRect{.left = 0,
                                                   .top = 0,
                                                   .right = 640,
                                                   .bottom = 360},
                                             /*z_order=*/3,
                                             CompositionType::kDevice,
                                             DRM_FORMAT_NV12, kOpaque,
                                             BufferBlendMode::kNone,
                                             /*is_active=*/true);
  HwcLayer
      top_client = CompositorTestUtils::CreateLayer(&mock_display,
                                                    kFullScreenRect,
                                                    /*z_order=*/4,
                                                    CompositionType::kClient);

  std::vector<LayerMapping> mappings = {
      {&small_active, CompositionType::kInvalid},
      {&large_active, CompositionType::kInvalid},
      {&medium_active, CompositionType::kInvalid},
      {&top_client, CompositionType::kClient},
  };

  std::vector<LayerMapping>
      one_plane_result = mapper.AssignLayers(mappings,
                                             MaxDeviceLayersValidator(1));

  EXPECT_THAT(one_plane_result,
              ElementsAre(MatchesLayerMapping(&small_active,
                                              CompositionType::kInvalid, false),
                          MatchesLayerMapping(&large_active,
                                              CompositionType::kDevice, true),
                          MatchesLayerMapping(&medium_active,
                                              CompositionType::kInvalid, false),
                          MatchesLayerMapping(&top_client,
                                              CompositionType::kClient,
                                              false)));

  std::vector<LayerMapping>
      two_plane_result = mapper.AssignLayers(mappings,
                                             MaxDeviceLayersValidator(2));

  EXPECT_THAT(two_plane_result,
              ElementsAre(MatchesLayerMapping(&small_active,
                                              CompositionType::kInvalid, false),
                          MatchesLayerMapping(&large_active,
                                              CompositionType::kDevice, true),
                          MatchesLayerMapping(&medium_active,
                                              CompositionType::kDevice, true),
                          MatchesLayerMapping(&top_client,
                                              CompositionType::kClient,
                                              false)));
}

TEST(HolePunchUnderlayMapperTest,
     PrioritizesSmallActiveLayerOverLargeInactiveLayer) {
  HolePunchUnderlayMapper mapper;
  MockCompositorDisplay mock_display;

  HwcLayer large_inactive = CreateBufferLayer(&mock_display, kFullScreenRect,
                                              /*z_order=*/1,
                                              CompositionType::kDevice,
                                              DRM_FORMAT_XRGB8888, kOpaque,
                                              BufferBlendMode::kNone,
                                              /*is_active=*/false);
  HwcLayer small_active = CreateBufferLayer(&mock_display,
                                            IRect{.left = 0,
                                                  .top = 0,
                                                  .right = 100,
                                                  .bottom = 100},
                                            /*z_order=*/2,
                                            CompositionType::kDevice,
                                            DRM_FORMAT_XRGB8888, kOpaque,
                                            BufferBlendMode::kNone,
                                            /*is_active=*/true);
  HwcLayer
      top_client = CompositorTestUtils::CreateLayer(&mock_display,
                                                    kFullScreenRect,
                                                    /*z_order=*/3,
                                                    CompositionType::kClient);

  std::vector<LayerMapping> mappings = {
      {&large_inactive, CompositionType::kInvalid},
      {&small_active, CompositionType::kInvalid},
      {&top_client, CompositionType::kClient},
  };

  std::vector<LayerMapping>
      result = mapper.AssignLayers(mappings, MaxDeviceLayersValidator(1));

  EXPECT_THAT(result,
              ElementsAre(MatchesLayerMapping(&large_inactive,
                                              CompositionType::kInvalid, false),
                          MatchesLayerMapping(&small_active,
                                              CompositionType::kDevice, true),
                          MatchesLayerMapping(&top_client,
                                              CompositionType::kClient,
                                              false)));
}

// Priority order: large_nv12 (1st) > small_nv12 (2nd) > opaque_rgb (3rd).
// Expected: large_nv12 is promoted, small_nv12 is rejected by the validator
// and reverted, and opaque_rgb is promoted onto the second overlay plane.
TEST(HolePunchUnderlayMapperTest,
     SkipsValidatorRejectedCandidateAndPromotesLowerPriorityCandidate) {
  HolePunchUnderlayMapper mapper;
  MockCompositorDisplay mock_display;

  HwcLayer bottom_client = CompositorTestUtils::
      CreateLayer(&mock_display, kFullScreenRect, /*z_order=*/1,
                  CompositionType::kClient);
  HwcLayer small_nv12 = CreateBufferLayer(&mock_display,
                                          IRect{.left = 0,
                                                .top = 0,
                                                .right = 640,
                                                .bottom = 360},
                                          /*z_order=*/2,
                                          CompositionType::kDevice,
                                          DRM_FORMAT_NV12, kOpaque,
                                          BufferBlendMode::kNone,
                                          /*is_active=*/true);
  HwcLayer large_nv12 = CreateBufferLayer(&mock_display,
                                          IRect{.left = 0,
                                                .top = 0,
                                                .right = 1280,
                                                .bottom = 720},
                                          /*z_order=*/3,
                                          CompositionType::kDevice,
                                          DRM_FORMAT_NV12, kOpaque,
                                          BufferBlendMode::kNone,
                                          /*is_active=*/true);
  HwcLayer opaque_rgb = CreateBufferLayer(&mock_display,
                                          IRect{.left = 0,
                                                .top = 0,
                                                .right = 500,
                                                .bottom = 400},
                                          /*z_order=*/4,
                                          CompositionType::kDevice,
                                          DRM_FORMAT_ABGR8888, kOpaque,
                                          BufferBlendMode::kNone,
                                          /*is_active=*/true);
  HwcLayer
      top_client = CompositorTestUtils::CreateLayer(&mock_display,
                                                    kFullScreenRect,
                                                    /*z_order=*/5,
                                                    CompositionType::kClient);

  std::vector<LayerMapping> mappings = {
      {&bottom_client, CompositionType::kClient},
      {&small_nv12, CompositionType::kInvalid},
      {&large_nv12, CompositionType::kInvalid},
      {&opaque_rgb, CompositionType::kInvalid},
      {&top_client, CompositionType::kClient},
  };

  auto single_nv12_two_planes_validator =
      [](const std::vector<LayerMapping>& layers) {
        size_t device_count = 0;
        size_t nv12_device_count = 0;
        for (const auto& mapping : layers) {
          if (mapping.composition_type != CompositionType::kDevice) {
            continue;
          }
          device_count++;
          const auto& bi = mapping.layer->GetLayerData().bi;
          if (bi.has_value() && bi->format == DRM_FORMAT_NV12) {
            nv12_device_count++;
          }
        }
        return device_count <= 2 && nv12_device_count <= 1;
      };

  std::vector<LayerMapping>
      result = mapper.AssignLayers(mappings, single_nv12_two_planes_validator);

  EXPECT_THAT(result,
              ElementsAre(MatchesLayerMapping(&bottom_client,
                                              CompositionType::kClient, false),
                          MatchesLayerMapping(&small_nv12,
                                              CompositionType::kInvalid, false),
                          MatchesLayerMapping(&large_nv12,
                                              CompositionType::kDevice, true),
                          MatchesLayerMapping(&opaque_rgb,
                                              CompositionType::kDevice, true),
                          MatchesLayerMapping(&top_client,
                                              CompositionType::kClient,
                                              false)));
}

TEST(HolePunchUnderlayMapperTest,
     PrioritizesNulloptDisplayFrameAsFullDisplaySize) {
  HolePunchUnderlayMapper mapper;
  MockCompositorDisplay mock_display;
  EXPECT_CALL(mock_display, GetSize())
      .Times(AnyNumber())
      .WillRepeatedly(Return(kFHDScreenSize));

  // Per DstRectInfo, display_frame.i_rect == std::nullopt represents the whole
  // display (1920x1080), so it should have higher priority than smaller layers.
  HwcLayer fullscreen_nullopt_rect = CreateBufferLayer(&mock_display,
                                                       kFullScreenRect,
                                                       /*z_order=*/1,
                                                       CompositionType::kDevice,
                                                       DRM_FORMAT_NV12, kOpaque,
                                                       BufferBlendMode::kNone,
                                                       /*is_active=*/true);
  fullscreen_nullopt_rect.SetLayerProperties({
      .display_frame = DstRectInfo{.i_rect = std::nullopt},
  });
  HwcLayer medium_active = CreateBufferLayer(&mock_display,
                                             IRect{.left = 0,
                                                   .top = 0,
                                                   .right = 640,
                                                   .bottom = 360},
                                             /*z_order=*/2,
                                             CompositionType::kDevice,
                                             DRM_FORMAT_NV12, kOpaque,
                                             BufferBlendMode::kNone,
                                             /*is_active=*/true);
  HwcLayer small_active = CreateBufferLayer(&mock_display,
                                            IRect{.left = 0,
                                                  .top = 0,
                                                  .right = 320,
                                                  .bottom = 180},
                                            /*z_order=*/3,
                                            CompositionType::kDevice,
                                            DRM_FORMAT_NV12, kOpaque,
                                            BufferBlendMode::kNone,
                                            /*is_active=*/true);
  HwcLayer
      top_client = CompositorTestUtils::CreateLayer(&mock_display,
                                                    kFullScreenRect,
                                                    /*z_order=*/4,
                                                    CompositionType::kClient);

  std::vector<LayerMapping> mappings = {
      {&fullscreen_nullopt_rect, CompositionType::kInvalid},
      {&medium_active, CompositionType::kInvalid},
      {&small_active, CompositionType::kInvalid},
      {&top_client, CompositionType::kClient},
  };

  std::vector<LayerMapping>
      result = mapper.AssignLayers(mappings, MaxDeviceLayersValidator(1));

  EXPECT_THAT(result,
              ElementsAre(MatchesLayerMapping(&fullscreen_nullopt_rect,
                                              CompositionType::kDevice, true),
                          MatchesLayerMapping(&medium_active,
                                              CompositionType::kInvalid, false),
                          MatchesLayerMapping(&small_active,
                                              CompositionType::kInvalid, false),
                          MatchesLayerMapping(&top_client,
                                              CompositionType::kClient,
                                              false)));
}

}  // namespace android::drm_hwcomposer

// NOLINTEND(readability-magic-numbers)
