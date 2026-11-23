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
#include "compositor/mapper/HolePunchUnderlayMapper.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <vector>

#include "compositor/LayerData.h"
#include "compositor/mapper/LayerMapper.h"
#include "compositor/mapper/MapperUtils.h"
#include "hwc/HwcLayer.h"

namespace android::drm_hwcomposer {
namespace {

// A layer's holepunch priority score is arbitrarily determined to be:
// on-screen area * fps.
float CalculateHolePunchPriority(const HwcLayer* layer) {
  const auto now = std::chrono::steady_clock::now();
  const float fps = layer->GetLayerData().frame_time_history.CalculateFps(now);

  return static_cast<float>(layer->GetPixOps()) * fps;
}
}  // namespace

std::vector<LayerMapping> HolePunchUnderlayMapper::AssignLayers(
    const std::vector<LayerMapping>& layers,
    const MappingValidator& validator) const {
  if (layers.empty()) {
    return layers;
  }
  std::vector<LayerMapping> new_mapping = layers;

  // Collect all hole punch candidate layers.
  std::vector<std::reference_wrapper<LayerMapping>> hole_punch_candidates;
  for (auto& layer_mapping : new_mapping) {
    auto& [layer, composition_type, is_hole_punch_candidate] = layer_mapping;
    // Only proceed for device composition eligible layers.
    const CompositionType sf_type = layer->GetSfType();
    if (sf_type != CompositionType::kDevice) {
      continue;
    }

    // If the layer was already marked, there is a reason why it can't
    // be device composited that should be respected  .
    if (composition_type != CompositionType::kInvalid) {
      continue;
    }

    if (IsOpaque(layer)) {
      hole_punch_candidates.emplace_back(layer_mapping);
    }
  }

  // Sort list from highest to lowest score.
  std::sort(hole_punch_candidates.begin(), hole_punch_candidates.end(),
            [](const LayerMapping& a, const LayerMapping& b) {
              return CalculateHolePunchPriority(a.layer) >
                     CalculateHolePunchPriority(b.layer);
            });

  // Validate then update composition type in order.
  for (auto& layer_mapping : hole_punch_candidates) {
    auto& [layer, composition_type,
           is_holepunch_candidate] = layer_mapping.get();

    auto prev_composition_type = composition_type;
    composition_type = CompositionType::kDevice;
    is_holepunch_candidate = true;

    if (!validator(new_mapping)) {
      composition_type = prev_composition_type;
      is_holepunch_candidate = false;
      continue;
    }
  }

  return new_mapping;
}
};  // namespace android::drm_hwcomposer
