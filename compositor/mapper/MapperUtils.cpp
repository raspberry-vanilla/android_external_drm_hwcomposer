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
#include "compositor/mapper/MapperUtils.h"

#include <drm/drm_fourcc.h>

#include <cstdint>
#include <memory>

#include "compositor/ICompositorDisplay.h"
#include "compositor/LayerData.h"
#include "drm/DrmPlane.h"
#include "hwc/HwcLayer.h"

namespace android::drm_hwcomposer {
namespace {

#ifndef DRM_FORMAT_P010
#define DRM_FORMAT_P010 fourcc_code('P', '0', '1', '0')
#endif

bool FourccHasNoOpacityChannel(uint32_t format) {
  constexpr uint32_t kFirstChannelX = fourcc_code('X', 0, 0, 0);
  constexpr uint32_t kMaskFirstChannel = 0xff;
  constexpr uint32_t kSecondChannelX = fourcc_code(0, 'X', 0, 0);
  constexpr uint32_t kMaskSecondChannel = 0xff00;

  return (format & kMaskFirstChannel) == kFirstChannelX ||
         (format & kMaskSecondChannel) == kSecondChannelX;
}

bool IsOpaqueBufferFormat(const HwcLayer* layer) {
  const auto& buffer_info = layer->GetLayerData().bi;
  // Formats are from BufferInfoGetter::DrmFormatToBpp().
  return buffer_info.has_value() &&
         (buffer_info->format == DRM_FORMAT_NV12 ||
          buffer_info->format == DRM_FORMAT_P010 ||
          FourccHasNoOpacityChannel(buffer_info->format));
}
}  // namespace

bool IsLayerCached(const HwcLayer& layer) {
  const float alpha = layer.GetLayerData().pi.alpha;
  // The implicit contract between SF and HWC on layer caching is that cached
  // layers are set to have 0.0f alpha, except for one in the set representing
  // all layers.
  constexpr float kCachedLayerOpacity = 0.0F;
  return alpha == kCachedLayerOpacity;
}

bool HardwareSupportsLayerType(CompositionType comp_type) {
  return comp_type == CompositionType::kDevice ||
         comp_type == CompositionType::kCursor ||
         comp_type == CompositionType::kDeviceOccluded;
}

bool MustBeClientComposited(const ICompositorDisplay* display,
                            const HwcLayer* layer) {
  // As per Composition.aidl, if Composition is CLIENT, HWC is not allowed to
  // request a change.
  return !HardwareSupportsLayerType(layer->GetSfType()) ||
         !layer->IsLayerUsableAsDevice() || display->CtmByGpu() ||
         (layer->GetLayerData().pi.RequireScalingOrPhasing() &&
          display->ForcedScalingWithGpu());
}

bool DisplayCanUseCursorPlane(const ICompositorDisplay* display,
                              const HwcLayer* cursor_layer) {
  const auto cursor_plane = display->GetCursorPlane();

  return cursor_layer != nullptr && cursor_plane != nullptr &&
         !MustBeClientComposited(display, cursor_layer) &&
         cursor_plane->Get()->IsValidForLayer(&cursor_layer->GetLayerData()) &&
         // TODO: Add a check for cursor plane color transform support.
         !display->CursorPlaneNeedsColorPipeline(*cursor_layer);
}

bool IsVideoBufferFormat(const HwcLayer* layer) {
  const auto& buffer_info = layer->GetLayerData().bi;
  return buffer_info.has_value() && (buffer_info->format == DRM_FORMAT_NV12 ||
                                     buffer_info->format == DRM_FORMAT_P010);
}

bool IsOpaque(const HwcLayer* layer) {
  const auto& layer_data = layer->GetLayerData();

  if (layer_data.pi.alpha < kAlphaOpaque) {
    return false;
  }

  if (layer_data.solid_color.has_value()) {
    return layer_data.solid_color->a >= kAlphaOpaque;
  }

  if (IsOpaqueBufferFormat(layer)) {
    return true;
  }

  // SurfaceFlinger marks the |blend_mode| to kNone if and only if it considers
  // the layer to be fully opaque. Refer to how
  // LayerFECompositionState::isOpaque is set.
  if (layer_data.bi.has_value() &&
      layer_data.bi->blend_mode == BufferBlendMode::kNone) {
    return true;
  }

  return false;
}

};  // namespace android::drm_hwcomposer
