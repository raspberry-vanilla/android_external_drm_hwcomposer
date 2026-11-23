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

#include <cstdint>
#include <optional>
#include <vector>

#include "backend/BackendDisplayCapabilities.h"
#include "compositor/DisplayInfo.h"
#include "drm/DrmMode.h"

namespace sdm {
class SDMDisplayCapsIntf;
class SDMDisplaySettingsIntf;
}  // namespace sdm

namespace android::drm_hwcomposer {

class SdmAtomicStateManager;

class SdmDisplayCapabilities : public BackendDisplayCapabilities {
 public:
  SdmDisplayCapabilities(uint64_t sdm_display_id,
                         const SdmAtomicStateManager* state_manager,
                         sdm::SDMDisplayCapsIntf* caps_intf,
                         sdm::SDMDisplaySettingsIntf* settings_intf);

  std::optional<bool> GetWritebackSupportOverride() const override;
  std::optional<WritebackAttributes> GetWritebackAttributes() const override;
  std::optional<DisplayDecorationSupport> GetDisplayDecorationSupport()
      const override;
  std::optional<bool> GetHardwareColorTransformOverride() const override;
  std::optional<std::vector<ColorMode>> GetColorModeOverrides() const override;
  std::vector<DrmMode> FilterModes(
      const std::vector<DrmMode>& modes) const override;
  std::optional<std::vector<Hdr>> GetHdrTypesOverride() const override;
  bool SkipHolePunchLayerReordering() const override;

 private:
  std::optional<DisplayDecorationSupport> QueryDisplayDecorationSupport() const;

  const SdmAtomicStateManager* state_manager_;
  sdm::SDMDisplayCapsIntf* caps_intf_;
  sdm::SDMDisplaySettingsIntf* settings_intf_;
  uint64_t sdm_display_id_;
  std::optional<DisplayDecorationSupport> display_decoration_support_;
};

}  // namespace android::drm_hwcomposer
