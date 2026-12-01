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

#pragma once

#include <optional>
#include <vector>

#include <aidl/android/hardware/graphics/common/Hdr.h>

#include "compositor/DisplayInfo.h"
#include "drm/DrmMode.h"

namespace android::drm_hwcomposer {

using Hdr = aidl::android::hardware::graphics::common::Hdr;

// Per-display capabilities associated with a DrmDisplayPipeline.
class BackendDisplayCapabilities {
 public:
  virtual std::optional<std::vector<Hdr>> GetHdrTypesOverride() const {
    return std::nullopt;
  }

  // Returns true if the Backend implementation has provided an override for the
  // supported ColorModes.
  virtual std::optional<std::vector<ColorMode>> GetColorModeOverrides() const {
    return std::nullopt;
  }

  // Filters the list of DRM modes. Returns only the modes supported by the
  // backend. Only the returned DrmModes will be passed to the backend through
  // AtomicCommitArgs.
  virtual std::vector<DrmMode> FilterModes(
      const std::vector<DrmMode> &modes) const {
    return modes;
  }

  // Returns an override for Hardware Color Transform support, or std::nullopt
  // to fall through to DRM/KMS CRTC CTM property detection.
  virtual std::optional<bool> GetHardwareColorTransformOverride() const {
    return std::nullopt;
  }

  // Returns an override for display writeback/readback support, or std::nullopt
  // to fall through to DRM/KMS writeback connector detection.
  virtual std::optional<bool> GetWritebackSupportOverride() const {
    return std::nullopt;
  }

  // Returns backend-specific writeback buffer attributes when supported.
  virtual std::optional<WritebackAttributes> GetWritebackAttributes() const {
    return std::nullopt;
  }

  // Returns backend-specific display decoration support when supported.
  virtual std::optional<DisplayDecorationSupport> GetDisplayDecorationSupport()
      const {
    return std::nullopt;
  }

  virtual bool SkipHolePunchLayerReordering() const {
    return false;
  }

  virtual ~BackendDisplayCapabilities() = 0;
};

inline BackendDisplayCapabilities::~BackendDisplayCapabilities() = default;

}  // namespace android::drm_hwcomposer
