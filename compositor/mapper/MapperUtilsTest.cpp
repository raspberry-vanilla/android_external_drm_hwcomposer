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

#include <gtest/gtest.h>

#include <drm/drm_fourcc.h>

#include <cstdint>
#include <optional>
#include <string>

#include "bufferinfo/BufferInfo.h"
#include "compositor/CompositorTestUtils.h"
#include "compositor/LayerData.h"
#include "compositor/mapper/MapperUtils.h"
#include "hwc/HwcLayer.h"

namespace android::drm_hwcomposer {
namespace {

#ifndef DRM_FORMAT_P010
#define DRM_FORMAT_P010 fourcc_code('P', '0', '1', '0')
#endif

constexpr IRect kTestRect{.left = 0, .top = 0, .right = 1920, .bottom = 1080};
constexpr float kTranslucentAlpha = 0.5F;
constexpr float kCachedAlpha = 0.0F;

struct FormatTestParam {
  uint32_t format;
  const char* name;
};

HwcLayer CreateBufferLayer(
    ICompositorDisplay* display, uint32_t format, float alpha = kAlphaOpaque,
    std::optional<BufferBlendMode> blend_mode = std::nullopt) {
  HwcLayer layer = CompositorTestUtils::CreateLayer(display, kTestRect,
                                                    /*z_order=*/1,
                                                    CompositionType::kDevice,
                                                    alpha, format);
  if (blend_mode.has_value()) {
    layer.SetLayerProperties({.blend_mode = blend_mode});
  }
  return layer;
}

HwcLayer CreateSolidColorLayer(ICompositorDisplay* display, float solid_alpha,
                               float layer_alpha = kAlphaOpaque) {
  HwcLayer layer(display);
  layer.SetLayerProperties({
      .composition_type = CompositionType::kSolidColor,
      .display_frame = DstRectInfo{.i_rect = kTestRect},
      .solid_color = SolidColor{.r = 1.0F,
                                .g = 1.0F,
                                .b = 1.0F,
                                .a = solid_alpha},
      .alpha = layer_alpha,
      .z_order = 1,
  });
  return layer;
}
}  // namespace

TEST(MapperUtilsTest, IsOpaqueEmptyLayerIsFalse) {
  MockCompositorDisplay mock_display;
  HwcLayer layer(&mock_display);

  EXPECT_FALSE(IsOpaque(&layer));

  layer.SetLayerProperties({
      .blend_mode = BufferBlendMode::kNone,
      .alpha = kAlphaOpaque,
  });
  EXPECT_FALSE(IsOpaque(&layer));
}

TEST(MapperUtilsTest, IsOpaqueSolidColor) {
  MockCompositorDisplay mock_display;
  HwcLayer opaque_solid = CreateSolidColorLayer(&mock_display,
                                                /*solid_alpha=*/kAlphaOpaque,
                                                /*layer_alpha=*/kAlphaOpaque);
  EXPECT_TRUE(IsOpaque(&opaque_solid));
}

TEST(MapperUtilsTest, IsOpaqueTransulcentSolidColor) {
  MockCompositorDisplay mock_display;
  HwcLayer translucent_solid = CreateSolidColorLayer(
      &mock_display,
      /*solid_alpha=*/kTranslucentAlpha,
      /*layer_alpha=*/kAlphaOpaque);
  EXPECT_FALSE(IsOpaque(&translucent_solid));

  HwcLayer
      transparent_solid = CreateSolidColorLayer(&mock_display,
                                                /*solid_alpha=*/0.0F,
                                                /*layer_alpha=*/kAlphaOpaque);
  EXPECT_FALSE(IsOpaque(&transparent_solid));
}

TEST(MapperUtilsTest, IsOpaqueTransulcentLayerSolidColor) {
  MockCompositorDisplay mock_display;
  HwcLayer translucent_plane_alpha = CreateSolidColorLayer(
      &mock_display,
      /*solid_alpha=*/kAlphaOpaque,
      /*layer_alpha=*/kTranslucentAlpha);
  EXPECT_FALSE(IsOpaque(&translucent_plane_alpha));

  HwcLayer cached_solid = CreateSolidColorLayer(&mock_display,
                                                /*solid_alpha=*/kAlphaOpaque,
                                                /*layer_alpha=*/kCachedAlpha);
  EXPECT_FALSE(IsOpaque(&cached_solid));
}

TEST(MapperUtilsTest, IsOpaqueInvalidFormatBuffer) {
  MockCompositorDisplay mock_display;

  HwcLayer undefined_blend = CreateBufferLayer(&mock_display,
                                               DRM_FORMAT_INVALID, kAlphaOpaque,
                                               BufferBlendMode::kUndefined);
  EXPECT_FALSE(IsOpaque(&undefined_blend));

  HwcLayer premult_blend = CreateBufferLayer(&mock_display, DRM_FORMAT_INVALID,
                                             kAlphaOpaque,
                                             BufferBlendMode::kPreMult);
  EXPECT_FALSE(IsOpaque(&premult_blend));

  HwcLayer none_blend = CreateBufferLayer(&mock_display, DRM_FORMAT_INVALID,
                                          kAlphaOpaque, BufferBlendMode::kNone);
  EXPECT_TRUE(IsOpaque(&none_blend));
}

class MapperUtilsOpaqueFormatTest
    : public testing::TestWithParam<FormatTestParam> {};

TEST_P(MapperUtilsOpaqueFormatTest, OpaqueRegardlessOfBlendMode) {
  MockCompositorDisplay mock_display;
  const uint32_t format = GetParam().format;

  for (const BufferBlendMode blend_mode :
       {BufferBlendMode::kUndefined, BufferBlendMode::kNone,
        BufferBlendMode::kPreMult, BufferBlendMode::kCoverage}) {
    HwcLayer layer = CreateBufferLayer(&mock_display, format, kAlphaOpaque,
                                       blend_mode);
    EXPECT_TRUE(IsOpaque(&layer));
  }
}

TEST_P(MapperUtilsOpaqueFormatTest, NotOpaqueWhenLayerAlphaBelowOpaque) {
  MockCompositorDisplay mock_display;
  const uint32_t format = GetParam().format;

  HwcLayer translucent_layer = CreateBufferLayer(&mock_display, format,
                                                 kTranslucentAlpha,
                                                 BufferBlendMode::kNone);
  EXPECT_FALSE(IsOpaque(&translucent_layer));

  HwcLayer cached_layer = CreateBufferLayer(&mock_display, format, kCachedAlpha,
                                            BufferBlendMode::kNone);
  EXPECT_FALSE(IsOpaque(&cached_layer));
}

INSTANTIATE_TEST_SUITE_P(
    OpaqueFormats, MapperUtilsOpaqueFormatTest,
    testing::Values(FormatTestParam{DRM_FORMAT_NV12, "NV12"},
                    FormatTestParam{DRM_FORMAT_P010, "P010"},
                    FormatTestParam{DRM_FORMAT_XRGB8888, "XRGB8888"},
                    FormatTestParam{DRM_FORMAT_XBGR8888, "XBGR8888"},
                    FormatTestParam{DRM_FORMAT_RGBX8888, "RGBX8888"},
                    FormatTestParam{DRM_FORMAT_BGRX8888, "BGRX8888"},
                    FormatTestParam{DRM_FORMAT_XRGB2101010, "XRGB2101010"},
                    FormatTestParam{DRM_FORMAT_XBGR2101010, "XBGR2101010"},
                    FormatTestParam{DRM_FORMAT_RGBX1010102, "RGBX1010102"},
                    FormatTestParam{DRM_FORMAT_BGRX1010102, "BGRX1010102"},
                    FormatTestParam{DRM_FORMAT_XRGB16161616, "XRGB16161616"},
                    FormatTestParam{DRM_FORMAT_XBGR16161616, "XBGR16161616"},
                    FormatTestParam{DRM_FORMAT_XRGB16161616F, "XRGB16161616F"},
                    FormatTestParam{DRM_FORMAT_XBGR16161616F, "XBGR16161616F"}),
    [](const testing::TestParamInfo<FormatTestParam>& info) {
      return std::string(info.param.name);
    });

class MapperUtilsAlphaFormatTest
    : public testing::TestWithParam<FormatTestParam> {};

TEST_P(MapperUtilsAlphaFormatTest, OpaqueOnlyWhenBlendModeIsNone) {
  MockCompositorDisplay mock_display;
  const uint32_t format = GetParam().format;

  HwcLayer undefined_blend = CreateBufferLayer(&mock_display, format,
                                               kAlphaOpaque,
                                               BufferBlendMode::kUndefined);
  EXPECT_FALSE(IsOpaque(&undefined_blend));

  HwcLayer premult_blend = CreateBufferLayer(&mock_display, format,
                                             kAlphaOpaque,
                                             BufferBlendMode::kPreMult);
  EXPECT_FALSE(IsOpaque(&premult_blend));

  HwcLayer coverage_blend = CreateBufferLayer(&mock_display, format,
                                              kAlphaOpaque,
                                              BufferBlendMode::kCoverage);
  EXPECT_FALSE(IsOpaque(&coverage_blend));

  HwcLayer none_blend = CreateBufferLayer(&mock_display, format, kAlphaOpaque,
                                          BufferBlendMode::kNone);
  EXPECT_TRUE(IsOpaque(&none_blend));
}

TEST_P(MapperUtilsAlphaFormatTest, NotOpaqueWhenLayerAlphaBelowOpaque) {
  MockCompositorDisplay mock_display;
  const uint32_t format = GetParam().format;

  HwcLayer translucent_layer = CreateBufferLayer(&mock_display, format,
                                                 kTranslucentAlpha,
                                                 BufferBlendMode::kNone);
  EXPECT_FALSE(IsOpaque(&translucent_layer));

  HwcLayer cached_layer = CreateBufferLayer(&mock_display, format, kCachedAlpha,
                                            BufferBlendMode::kNone);
  EXPECT_FALSE(IsOpaque(&cached_layer));
}

INSTANTIATE_TEST_SUITE_P(
    AlphaFormats, MapperUtilsAlphaFormatTest,
    testing::Values(FormatTestParam{DRM_FORMAT_ARGB8888, "ARGB8888"},
                    FormatTestParam{DRM_FORMAT_ABGR8888, "ABGR8888"},
                    FormatTestParam{DRM_FORMAT_RGBA8888, "RGBA8888"},
                    FormatTestParam{DRM_FORMAT_BGRA8888, "BGRA8888"},
                    FormatTestParam{DRM_FORMAT_ARGB2101010, "ARGB2101010"},
                    FormatTestParam{DRM_FORMAT_ABGR2101010, "ABGR2101010"},
                    FormatTestParam{DRM_FORMAT_RGBA1010102, "RGBA1010102"},
                    FormatTestParam{DRM_FORMAT_BGRA1010102, "BGRA1010102"},
                    FormatTestParam{DRM_FORMAT_ARGB16161616, "ARGB16161616"},
                    FormatTestParam{DRM_FORMAT_ABGR16161616, "ABGR16161616"},
                    FormatTestParam{DRM_FORMAT_ARGB16161616F, "ARGB16161616F"},
                    FormatTestParam{DRM_FORMAT_ABGR16161616F, "ABGR16161616F"}),
    [](const testing::TestParamInfo<FormatTestParam>& info) {
      return std::string(info.param.name);
    });

}  // namespace android::drm_hwcomposer

// NOLINTEND(readability-magic-numbers)
