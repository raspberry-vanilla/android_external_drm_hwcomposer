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

#define LOG_TAG "drmhwc"  // NOLINT(cppcoreguidelines-macro-usage)

#include "backend/sdm/SdmDisplayCapabilities.h"

#include <cinttypes>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <system/graphics-base-v1.0.h>

#include <core/sdm_types.h>
#include <sdm_display_intf_caps.h>
#include <sdm_display_intf_settings.h>

#include "backend/BackendDisplayCapabilities.h"
#include "backend/sdm/SdmAtomicStateManager.h"
#include "backend/sdm/sdm_error.h"
#include "bufferinfo/BufferInfo.h"
#include "compositor/DisplayInfo.h"
#include "drm/DrmMode.h"
#include "utils/log.h"

namespace android::drm_hwcomposer {
namespace {
using sdm_error::ErrorToString;

std::optional<BufferFormat> SdmFormatToBufferFormat(int32_t sdm_format) {
  switch (sdm_format) {
    case HAL_PIXEL_FORMAT_RGBA_8888:
      return BufferFormat::kRgba8888;
    case HAL_PIXEL_FORMAT_RGBX_8888:
      return BufferFormat::kXrgb8888;
    case HAL_PIXEL_FORMAT_RGB_888:
      // SDM's ConcurrencyMgr::GetReadbackBufferAttributes hardcodes RGB_888,
      // which SnapAlloc rejects for GPU_TEXTURE allocations used by HWC3
      // readback clients (e.g., SurfaceFlinger and VTS). Advertise RGBA_8888
      // instead, which SDM's CWB pipeline writes directly via GetSDMFormat.
      return BufferFormat::kRgba8888;
    case HAL_PIXEL_FORMAT_RGBA_FP16:
      return BufferFormat::kRgbaFp16;
    case HAL_PIXEL_FORMAT_RGBA_1010102:
      return BufferFormat::kRgba1010102;
    default:
      ALOGW("Unsupported SDM format: 0x%x", sdm_format);
      return std::nullopt;
  }
}

std::optional<HwcColorspace> SdmDataspaceToHwcColorspace(int32_t dataspace) {
  switch (dataspace & HAL_DATASPACE_STANDARD_MASK) {
    case HAL_DATASPACE_STANDARD_BT601_625:
    case HAL_DATASPACE_STANDARD_BT601_625_UNADJUSTED:
    case HAL_DATASPACE_STANDARD_BT601_525:
    case HAL_DATASPACE_STANDARD_BT601_525_UNADJUSTED:
      return HwcColorspace::kBt601;
    case HAL_DATASPACE_STANDARD_DCI_P3:
      return HwcColorspace::kDciP3;
    case HAL_DATASPACE_STANDARD_BT2020:
    case HAL_DATASPACE_STANDARD_BT2020_CONSTANT_LUMINANCE:
      return HwcColorspace::kBt2020;
    case HAL_DATASPACE_STANDARD_BT709:
      return HwcColorspace::kBt709;
    case HAL_DATASPACE_STANDARD_UNSPECIFIED:
      return HwcColorspace::kDefault;
    default:
      ALOGW("Unsupported SDM dataspace: 0x%x", dataspace);
      return std::nullopt;
  }
}

std::optional<BufferFormat> SdmPixelFormatToBufferFormat(uint32_t sdm_format) {
  switch (sdm_format) {
    case sdm::SDMPixelFormat::PIXEL_FORMAT_R_8:
      return BufferFormat::kR8;
    case sdm::SDMPixelFormat::PIXEL_FORMAT_RGBA_8888:
      return BufferFormat::kRgba8888;
    case sdm::SDMPixelFormat::PIXEL_FORMAT_RGBX_8888:
      return BufferFormat::kXrgb8888;
    case sdm::SDMPixelFormat::PIXEL_FORMAT_RGBA_FP16:
      return BufferFormat::kRgbaFp16;
    case sdm::SDMPixelFormat::PIXEL_FORMAT_RGBA_1010102:
      return BufferFormat::kRgba1010102;
    default:
      ALOGW("Unsupported SDM pixel format: 0x%x", sdm_format);
      return std::nullopt;
  }
}

std::optional<AlphaInterpretation> SdmAlphaToAlphaInterpretation(
    uint32_t sdm_alpha) {
  switch (sdm_alpha) {
    case sdm::SDMAlphaInterpretation::COVERAGE:
      return AlphaInterpretation::kCoverage;
    case sdm::SDMAlphaInterpretation::MASK:
      return AlphaInterpretation::kMask;
    default:
      ALOGW("Unsupported SDM alpha interpretation: %u", sdm_alpha);
      return std::nullopt;
  }
}

}  // namespace

SdmDisplayCapabilities::SdmDisplayCapabilities(
    uint64_t sdm_display_id, const SdmAtomicStateManager* state_manager,
    sdm::SDMDisplayCapsIntf* caps_intf,
    sdm::SDMDisplaySettingsIntf* settings_intf)
    : state_manager_(state_manager),
      caps_intf_(caps_intf),
      settings_intf_(settings_intf),
      sdm_display_id_(sdm_display_id),
      display_decoration_support_(QueryDisplayDecorationSupport()) {
}

std::optional<bool> SdmDisplayCapabilities::GetWritebackSupportOverride()
    const {
  return GetWritebackAttributes().has_value();
}

std::optional<WritebackAttributes>
SdmDisplayCapabilities::GetWritebackAttributes() const {
  if (settings_intf_ == nullptr) {
    return std::nullopt;
  }
  int32_t format = 0;
  int32_t dataspace = 0;
  auto error = settings_intf_->GetReadbackBufferAttributes(sdm_display_id_,
                                                           &format, &dataspace);
  if (error != sdm::kErrorNone) {
    if (error == sdm::kErrorNotSupported) {
      ALOGV("GetReadbackBufferAttributes not supported for display %" PRIu64,
            sdm_display_id_);
    } else {
      ALOGE("GetReadbackBufferAttributes failed for display %" PRIu64 ": %s",
            sdm_display_id_, ErrorToString(error).c_str());
    }
    return std::nullopt;
  }
  auto buffer_format = SdmFormatToBufferFormat(format);
  auto colorspace = SdmDataspaceToHwcColorspace(dataspace);
  if (!buffer_format.has_value() || !colorspace.has_value()) {
    ALOGE("Unsupported writeback attributes for display %" PRIu64
          ": format=0x%x, dataspace=0x%x",
          sdm_display_id_, format, dataspace);
    return std::nullopt;
  }
  return WritebackAttributes{
      .format = *buffer_format,
      .colorspace = *colorspace,
  };
}

std::optional<DisplayDecorationSupport>
SdmDisplayCapabilities::QueryDisplayDecorationSupport() const {
  sdm::DisplayClass display_class{};
  auto error = caps_intf_->GetDisplayConnectionType(sdm_display_id_,
                                                    &display_class);
  if (error != sdm::kErrorNone) {
    ALOGE("GetDisplayConnectionType failed for display %" PRIu64 ": %s",
          sdm_display_id_, ErrorToString(error).c_str());
    return std::nullopt;
  }
  // Display decorations (hardware rounded corners and cutouts) describe the
  // physical shape of the built-in panel and must never be advertised on
  // pluggable/external or virtual displays.
  if (display_class != sdm::DISPLAY_CLASS_BUILTIN) {
    return std::nullopt;
  }
  uint32_t format = 0;
  uint32_t alpha = 0;
  error = settings_intf_->getDisplayDecorationSupport(sdm_display_id_, &format,
                                                      &alpha);
  if (error != sdm::kErrorNone) {
    ALOGV_IF(error == sdm::kErrorNotSupported,
             "getDisplayDecorationSupport not supported for display %" PRIu64,
             sdm_display_id_);
    ALOGE_IF(error != sdm::kErrorNotSupported,
             "getDisplayDecorationSupport failed for display %" PRIu64 ": %s",
             sdm_display_id_, ErrorToString(error).c_str());
    return std::nullopt;
  }
  auto buffer_format = SdmPixelFormatToBufferFormat(format);
  auto alpha_interp = SdmAlphaToAlphaInterpretation(alpha);
  if (!buffer_format.has_value() || !alpha_interp.has_value()) {
    ALOGE("Unsupported display decoration support for display %" PRIu64
          ": format=0x%x, alpha=%u",
          sdm_display_id_, format, alpha);
    return std::nullopt;
  }
  return DisplayDecorationSupport{
      .format = *buffer_format,
      .alpha_interpretation = *alpha_interp,
  };
}

std::optional<DisplayDecorationSupport>
SdmDisplayCapabilities::GetDisplayDecorationSupport() const {
  return display_decoration_support_;
}

std::optional<bool> SdmDisplayCapabilities::GetHardwareColorTransformOverride()
    const {
  if (caps_intf_ == nullptr) {
    return std::nullopt;
  }
  sdm::DisplayClass display_class{};
  auto error = caps_intf_->GetDisplayConnectionType(sdm_display_id_,
                                                    &display_class);
  if (error != sdm::kErrorNone) {
    ALOGE("GetDisplayConnectionType failed for display %" PRIu64 ": %s",
          sdm_display_id_, ErrorToString(error).c_str());
    return std::nullopt;
  }
  return display_class == sdm::DISPLAY_CLASS_BUILTIN;
}

std::optional<std::vector<ColorMode>>
SdmDisplayCapabilities::GetColorModeOverrides() const {
  return state_manager_->GetColorModes();
}

std::vector<DrmMode> SdmDisplayCapabilities::FilterModes(
    const std::vector<DrmMode>& modes) const {
  return state_manager_->FilterModes(modes);
}

std::optional<std::vector<Hdr>> SdmDisplayCapabilities::GetHdrTypesOverride()
    const {
  if (caps_intf_ == nullptr) {
    return std::nullopt;
  }
  uint32_t count = 0;
  float max_lum = 0;
  float max_avg_lum = 0;
  float min_lum = 0;

  auto error = caps_intf_->GetHdrCapabilities(sdm_display_id_, &count, nullptr,
                                              &max_lum, &max_avg_lum, &min_lum);
  if (error != sdm::kErrorNone) {
    ALOGE("GetHdrCapabilities failed for display %" PRIu64 ": %s",
          sdm_display_id_, ErrorToString(error).c_str());
    return std::nullopt;
  }

  std::vector<Hdr> types;
  if (count > 0) {
    std::vector<int32_t> sdm_types(count);
    error = caps_intf_->GetHdrCapabilities(sdm_display_id_, &count,
                                           sdm_types.data(), &max_lum,
                                           &max_avg_lum, &min_lum);
    if (error != sdm::kErrorNone) {
      ALOGE("GetHdrCapabilities failed for display %" PRIu64 ": %s",
            sdm_display_id_, ErrorToString(error).c_str());
      return std::nullopt;
    }
    types.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
      types[i] = static_cast<Hdr>(sdm_types[i]);
    }
  }

  std::string types_str;
  for (auto t : types) {
    if (!types_str.empty()) {
      types_str += ", ";
    }
    types_str += std::to_string(static_cast<int>(t));
  }

  ALOGI("SDM HDR Capabilities for display %" PRIu64
        ": max_lum=%f, max_avg_lum=%f, min_lum=%f, count=%u, types=[%s]",
        sdm_display_id_, max_lum, max_avg_lum, min_lum, count,
        types_str.c_str());

  return types;
}

bool SdmDisplayCapabilities::SkipHolePunchLayerReordering() const {
  return true;
}

}  // namespace android::drm_hwcomposer
