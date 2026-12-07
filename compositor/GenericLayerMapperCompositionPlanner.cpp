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
#include "GenericLayerMapperCompositionPlanner.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "compositor/CompositionPlanner.h"
#include "compositor/FlatteningController.h"
#include "compositor/ICompositorDisplay.h"
#include "compositor/LayerData.h"
#include "compositor/ShortCircuitor.h"
#include "compositor/mapper/LayerMapper.h"
#include "compositor/mapper/MapperUtils.h"
#include "drm/CommitStatus.h"
#include "hwc/HwcLayer.h"
#include "utils/ColorUtil.h"
#include "utils/properties.h"

namespace android::drm_hwcomposer {

namespace {

// Sort from lowest (front) to highest Z.
void SortLayerMappingAscendingZ(std::vector<LayerMapping>& layers) {
  std::stable_sort(layers.begin(), layers.end(),
                   [](const LayerMapping& lhs, const LayerMapping& rhs) {
                     return lhs.layer->GetZOrder() < rhs.layer->GetZOrder();
                   });
}

std::vector<LayerMapping> CreateZOrderedLayerMapping(
    const std::vector<const HwcLayer*>& layers) {
  std::vector<LayerMapping> mapping;
  mapping.reserve(layers.size());
  for (const auto* layer : layers) {
    mapping.push_back({layer, CompositionType::kInvalid});
  }

  // This is likely a no-op as the layers are passed in sorted.
  SortLayerMappingAscendingZ(mapping);

  return mapping;
}

CompositionPlanner::CompositionTypeMap ToCompositionTypes(
    const std::vector<LayerMapping>& layers) {
  CompositionPlanner::CompositionTypeMap composition_types;
  for (const auto& [layer, composition_type, _] : layers) {
    composition_types[layer] = composition_type;
  }
  return composition_types;
}

// Requires z-ordered |layers|.
const HwcLayer* GetCursorLayer(const std::vector<LayerMapping>& layers) {
  if (layers.empty()) {
    return nullptr;
  }
  // If a cursor layer is present, it has the highest Z-order.
  const auto& cursor_candidate = layers.back();
  return cursor_candidate.layer->GetSfType() == CompositionType::kCursor
             ? cursor_candidate.layer
             : nullptr;
}

bool IsCursorPlaneUsed(const std::vector<LayerMapping>& layers) {
  if (layers.empty()) {
    return false;
  }
  // |layers| is sorted from lowest to highest Z. If a cursor is present, then
  // it must have the highest Z and therefore can only exist at the back.
  return layers.back().composition_type == CompositionType::kCursor;
}

// Convert all undetermined layers into client layers.
std::vector<LayerMapping> InvalidToClientLayers(
    const std::vector<LayerMapping>& layers) {
  std::vector<LayerMapping> new_mapping = layers;
  for (auto& [_, composition_type, _2] : new_mapping) {
    if (composition_type == CompositionType::kInvalid) {
      composition_type = CompositionType::kClient;
    }
  }

  return new_mapping;
}

// |layers| must not have any kInvalid types as this function needs to compute
// the client composition range.
std::vector<const HwcLayer*> ToPunchedOutLayers(
    const std::vector<LayerMapping>& layers) {
  uint32_t top_client_z = 0;
  for (const auto& [layer, composition_type, _] : layers) {
    if (composition_type == CompositionType::kClient) {
      top_client_z = std::max(top_client_z, layer->GetZOrder());
    }
  }

  std::vector<const HwcLayer*> punched_out_layers;
  for (const auto& [layer, composition_type, punched_out] : layers) {
    // Layer already above the client target doesn't need to hole punch. That
    // would just make things wrong!
    if (punched_out && layer->GetZOrder() < top_client_z &&
        composition_type == CompositionType::kDevice) {
      punched_out_layers.push_back(layer);
    }
  }
  return punched_out_layers;
}

CompositionPlanner::ValidatedComposition CreateValidatedComposition(
    const std::vector<LayerMapping>& layers) {
  const std::vector<LayerMapping> test_layers = InvalidToClientLayers(layers);
  CompositionPlanner::ValidatedComposition validated_composition =
      {.composition_types = ToCompositionTypes(test_layers),
       .punch_out_layers = ToPunchedOutLayers(test_layers)};
  return validated_composition;
}

std::vector<LayerMapping> CreateLayerMappings(
    const CompositionPlanner::ValidatedComposition& composition) {
  std::vector<LayerMapping> layers;
  for (const auto& [layer, ctype] : composition.composition_types) {
    const bool is_hole_punched = std::find(composition.punch_out_layers.begin(),
                                           composition.punch_out_layers.end(),
                                           layer) !=
                                 composition.punch_out_layers.end();

    layers.push_back({
        .layer = layer,
        .composition_type = ctype,
        .is_hole_punch_candidate = is_hole_punched,
    });
  }

  SortLayerMappingAscendingZ(layers);

  return layers;
}

// If >= 0, then the mapping described by |layers| is valid.
// If < 0, then |layers| is invalid as it uses more planes than available.
int CountRemainingPlanes(const ICompositorDisplay* display,
                         const std::vector<LayerMapping>& layers) {
  int num_available_planes = static_cast<int>(display->GetNumAvailablePlanes());

  bool has_client_layers = false;
  for (const auto& [_, composition_type, _2] : layers) {
    // Specifically exclude kDeviceOccluded as they don't use up planes.
    if (composition_type == CompositionType::kDevice) {
      // TODO: account for platform-specific layer costing.
      num_available_planes--;
    } else if (composition_type == CompositionType::kClient ||
               // Invalid layers should be treated as client composited to be
               // conservative.
               composition_type == CompositionType::kInvalid) {
      has_client_layers = true;
    }
  }

  if (has_client_layers) {
    num_available_planes--;
  }

  return num_available_planes;
}

bool NoOpValidator(const std::vector<LayerMapping>& /*unused*/) {
  return true;
}

// Tests |proposed_layers| and updates |layers_to_update| and
// |composition_to_update| if the proposed layer composition is valid.
CommitStatus TestLayerMappings(
    std::vector<LayerMapping>&& proposed_layers,
    const ICompositorDisplay* display,
    std::vector<LayerMapping>& layers_to_update,
    std::optional<CompositionPlanner::ValidatedComposition>&
        composition_to_update) {
  CompositionPlanner::ValidatedComposition
      new_composition = CreateValidatedComposition(proposed_layers);

  const auto result = display->TestComposition(new_composition);
  if (result.success) {
    layers_to_update = std::move(proposed_layers);
    composition_to_update = std::move(new_composition);
  }

  return result;
}

// Updates |composition_to_update| if the proposed composition is valid.
CommitStatus TestLayerMappings(
    const std::vector<LayerMapping>& layers, const ICompositorDisplay* display,
    std::optional<CompositionPlanner::ValidatedComposition>&
        composition_to_update) {
  CompositionPlanner::ValidatedComposition
      new_composition = CreateValidatedComposition(layers);

  const auto result = display->TestComposition(new_composition);
  if (result.success) {
    composition_to_update = std::move(new_composition);
  }

  return result;
}

bool ValidateAgainstSfTypes(const std::vector<LayerMapping>& layers) {
  // NOLINTNEXTLINE(readability-use-anyofallof)
  for (const auto& [layer, composition_type, _] : layers) {
    // A layer can't be device composited if SurfaceFlinger requested client
    // composition.
    if (layer->GetSfType() == CompositionType::kClient &&
        (composition_type == CompositionType::kDevice ||
         composition_type == CompositionType::kCursor ||
         composition_type == CompositionType::kSolidColor)) {
      return false;
    }
  }

  return true;
}
}  // namespace

GenericLayerMapperCompositionPlanner::GenericLayerMapperCompositionPlanner(
    LayerMapper::MappingValidator backend_validator,
    bool enable_client_target_hole_punch)
    : cursor_mapper_(CompositionType::kCursor),
      backend_validator_(std::move(backend_validator)),
      enable_client_target_hole_punch_(
          enable_client_target_hole_punch ||
          Properties::EnableClearClientTargetHolePunching()) {
}

CompositionPlanner::ValidationResult
GenericLayerMapperCompositionPlanner::ValidateDisplay(
    const ICompositorDisplay* display) {
  // An element with higher stack order is always in front of an element with a
  // lower stack order.
  const auto hwclayers = display->GetOrderLayersByZPos();
  std::vector<LayerMapping> layers = CreateZOrderedLayerMapping(hwclayers);

  // Early check and exit for flattened scenes.
  const FlatteningController* flatcon = display->GetFlatCon();
  if (flatcon != nullptr && flatcon->ShouldFlatten()) {
    return {.composition = CreateFlattenedComposition(layers, FlattenReason::
                                                                  kStaticScene),
            .short_circuited = false};
  }

  if (display->CtmByGpu()) {
    return {.composition = CreateFlattenedComposition(layers,
                                                      FlattenReason::
                                                          kCtmWithOffset),
            .short_circuited = false};
  }

  if (CompositionPlanner::LayersUseDifferentColorGamuts(layers) &&
      !display->UseColorPipeline()) {
    return {.composition = CreateFlattenedComposition(
                layers, FlattenReason::kNoPerPlaneColorspaceSupport),
            .short_circuited = false};
  }

  // Check if short-circuit is applicable in this validation request. If so,
  // skip the validation and use the previously presented composition.
  {
    auto last_presented = ShortCircuitor::
        Get(ShortCircuitor::Config::FromProperties(),
            display->GetLastPresentedComposition(),
            ValidationRequestContext(*display, hwclayers));
    if (last_presented) {
      const auto validated = backend_validator_
                                 ? backend_validator_(
                                       CreateLayerMappings(*last_presented))
                                 : true;
      if (validated) {
        return {.composition = std::move(*last_presented),
                .short_circuited = true};
      }
      // Last presented plan will fail to present, so create a new mapping.
    }
  }

  layers = MapAllClientCompositionRequiredLayers(display, layers);

  const LayerMapper::MappingValidator validator =
      [display, this](const std::vector<LayerMapping>& layers) {
        return CountRemainingPlanes(display, layers) >= 0 &&
               ValidateAgainstSfTypes(layers) &&
               (backend_validator_ ? backend_validator_(layers) : true);
      };

  const CompositionType
      cursor_composition_type = GetCursorCompositionType(display, layers);
  cursor_mapper_.SetCursorPlaneType(cursor_composition_type);
  layers = cursor_mapper_.AssignLayers(layers, validator);

  // Mapping dealing with layer caching does not need any testing as they do
  // not consume actual hardware resources.
  layers = layer_caching_mapper_.AssignLayers(layers, validator);

  std::optional<ValidatedComposition> validated_composition = std::nullopt;
  CommitStatus commit_status;

  {
    auto new_layers = underlay_mapper_.AssignLayers(layers, validator);
    commit_status = TestLayerMappings(std::move(new_layers), display, layers,
                                      validated_composition);
  }

  if (enable_client_target_hole_punch_) {
    auto new_layers = hole_punch_mapper_.AssignLayers(layers, validator);
    commit_status = TestLayerMappings(std::move(new_layers), display, layers,
                                      validated_composition);
  }

  if (auto new_layers = leftover_mapper_.AssignLayers(layers, validator);
      new_layers != layers) {
    commit_status = TestLayerMappings(std::move(new_layers), display, layers,
                                      validated_composition);
  }

  // If UnderlayMapper and LeftoverMapper didn't produce a valid composition,
  // convert all unmapped layers into client composited layers and try.
  if (!validated_composition) {
    commit_status = TestLayerMappings(layers, display, validated_composition);
  }

  // Cursor fallback: convert all non-cursor layers to client composition and
  // reattempt.
  // The cursor layer is preserved as _either_ cursor _or_ device composited.
  if (!validated_composition && GetCursorLayer(layers) != nullptr) {
    if (IsCursorPlaneUsed(layers)) {
      layers = force_client_composition_mapper_.AssignLayers(layers, validator);
      layers.back().composition_type = CompositionType::kInvalid;
      layers = cursor_mapper_.AssignLayers(layers, validator);

      ValidatedComposition new_composition = ValidatedComposition{
          .composition_types = ToCompositionTypes(layers),
          .punch_out_layers = ToPunchedOutLayers(layers)};
      commit_status = display->TestComposition(new_composition);
      if (commit_status.success) {
        validated_composition = std::move(new_composition);
      }
    }
  }

  const bool success_before_flattening = validated_composition.has_value();

  // Final fallback: convert all layers to client composition.
  if (!success_before_flattening) {
    constexpr auto kFlattenReason = FlattenReason::kValidateFailed;
    validated_composition = CreateFlattenedComposition(layers, kFlattenReason);
    validated_composition->error_code = commit_status.error_code;
  }

  if (cursor_composition_type == CompositionType::kCursor) {
    validated_composition->cursor_plane_validated = success_before_flattening;
  }
  validated_composition->composition_plan.reset();
  return {.composition = std::move(*validated_composition),
          .short_circuited = false};
}

CompositionPlanner::ValidatedComposition
GenericLayerMapperCompositionPlanner::CreateFlattenedComposition(
    const std::vector<LayerMapping>& layers,
    FlattenReason flatten_reason) const {
  return ValidatedComposition{.composition_types = ToCompositionTypes(
                                  force_client_composition_mapper_
                                      .AssignLayers(layers, NoOpValidator)),
                              .punch_out_layers = {},
                              .composition_plan = nullptr,
                              .flatten_reason = flatten_reason};
}

CompositionType GenericLayerMapperCompositionPlanner::GetCursorCompositionType(
    const ICompositorDisplay* display,
    const std::vector<LayerMapping>& layers) const {
  if (Properties::BugfixCursorCtmOffset() &&
      display->GetColorTransformMatrix() &&
      ColorUtil::HasOffset(*display->GetColorTransformMatrix())) {
    return CompositionType::kClient;
  }

  // We ideally set the fallback type to kDevice, but if SF has already reserved
  // it as kClient, we must respect that.
  const auto* cursor_layer = GetCursorLayer(layers);
  auto fallback_type = CompositionType::kClient;
  if (cursor_layer != nullptr &&
      cursor_layer->GetSfType() != CompositionType::kClient) {
    fallback_type = CompositionType::kDevice;
  }

  if (DisplayCanUseCursorPlane(display, cursor_layer)) {
    // Create and test a composition using only cursor plane and all other
    // layers client-composited to infer whether the cursor plane can be used.
    auto test_mappings = force_client_composition_mapper_
                             .AssignLayers(layers, NoOpValidator);
    test_mappings.back().composition_type = CompositionType::kCursor;

    ValidatedComposition
        cursor_composition{.composition_types = ToCompositionTypes(
                               test_mappings),
                           .punch_out_layers = {}};
    return display->TestComposition(cursor_composition).success
               ? CompositionType::kCursor
               : fallback_type;
  }

  return fallback_type;
}

std::vector<LayerMapping>
GenericLayerMapperCompositionPlanner::MapAllClientCompositionRequiredLayers(
    const ICompositorDisplay* display,
    const std::vector<LayerMapping>& layers) {
  std::vector<LayerMapping> new_layers = layers;
  for (auto& [layer, composition_type, _] : new_layers) {
    if (MustBeClientComposited(display, layer)) {
      composition_type = CompositionType::kClient;
    }
  }

  return new_layers;
}

}  // namespace android::drm_hwcomposer
