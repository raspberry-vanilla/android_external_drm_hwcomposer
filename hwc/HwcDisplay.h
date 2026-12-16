/*
 * Copyright (C) 2022 The Android Open Source Project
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

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <ui/ColorSpace.h>

#include "bufferinfo/BufferInfo.h"
#include "compositor/CompositionPlanner.h"
#include "compositor/DisplayInfo.h"
#include "compositor/ICompositorDisplay.h"
#include "compositor/LayerData.h"
#include "compositor/PresentedCompositionCache.h"
#include "drm/DrmDisplayPipeline.h"
#include "drm/drm_mode.h"
#include "hwc/HwcDisplayConfigs.h"
#include "hwc/HwcLayer.h"
#include "hwc/HwcWriteback.h"
#include "utils/BacklightController.h"
#include "utils/EdidWrapper.h"
#include "utils/fd.h"

namespace android::hardware::graphics::common::V1_1 {
enum class RenderIntent;
}  // namespace android::hardware::graphics::common::V1_1

namespace aidl::android::hardware::graphics::common {
enum class Hdr;
}  // namespace aidl::android::hardware::graphics::common

namespace android::ui {
using aidl::android::hardware::graphics::common::Hdr;
using android::hardware::graphics::common::V1_1::RenderIntent;
}  // namespace android::ui

namespace android::drm_hwcomposer {

class ChangedLayer;
template <typename T>
class CommitStatusOr;
class DisplayConfigurationResultReporter;
class DisplayHotplugConnectModeDetectedAtomReporter;
class DrmHwc;
class FlatteningController;
class HdcpController;
class VSyncWorker;

struct AtomicCommitArgs;
struct AtomicCommitResult;
struct CommitStatus;
struct CompositionAttributes;
struct CompositionStats;
struct DrmDisplayPipeline;

using EdidWrapperUnique = std::unique_ptr<EdidWrapper>;

class FrontendDisplayBase {
 public:
  virtual ~FrontendDisplayBase() = default;
};

inline constexpr uint32_t kPrimaryDisplay = 0;
inline constexpr float kBrightnessUnset = -1;

inline constexpr ui::RenderIntent
    kVendorBoostedRenderIntent = static_cast<ui::RenderIntent>(256);

// NOLINTNEXTLINE
class HwcDisplay : public ICompositorDisplay {
 public:
  enum class Error {
    kNone,
    kBadParameter,
    kUnsupported,
  };

  enum ConfigError {
    kNone,
    kBadDisplay,
    kBadConfig,
    kSeamlessNotAllowed,
    kSeamlessNotPossible,
    kConfigFailed
  };

  enum DisplayType { kInternal, kExternal, kVirtual };
 
  enum class BootAnimationState {
    kActive,
    kCleanup,
    kInactive,
  };

  using PowerMode = android::drm_hwcomposer::PowerMode;

  HwcDisplay(DisplayHandle handle, bool is_virtual, DrmHwc *hwc);
  HwcDisplay(const HwcDisplay &) = delete;
  ~HwcDisplay() override;

  // Returns true if the display supports HDR and there are HDR layers in the
  // scene.
  bool HasHdrOutput() const;
  auto GetClientTargetFormat() const -> BufferFormat;

  auto GetColorMode() const -> ColorMode {
    return color_mode_;
  }

  auto GetColorTransformMatrix() const
      -> std::shared_ptr<const HalColorTransformMatrix> override {
    return color_matrix_;
  }

  void SetColorTransformMatrix(
      const HalColorTransformMatrix &color_transform_matrix);

  bool CursorPlaneNeedsColorPipeline(
      const HwcLayer &cursor_layer) const override;

  /* SetPipeline should be carefully used only by DrmHwcTwo hotplug handlers */
  bool SetPipeline(std::shared_ptr<DrmDisplayPipeline> pipeline);

  CommitStatus TestComposition(
      CompositionPlanner::ValidatedComposition &composition) const override;

  auto GetLastPresentedComposition() const
      -> const PresentedCompositionCache & override {
    return last_presented_composition_;
  }

  std::vector<const HwcLayer *> GetOrderLayersByZPos() const override;

  std::string Dump() const;

  auto GetDisplayName() const -> std::string;

  auto GetDisplayConfigs() const -> std::vector<HwcDisplayConfig>;
  bool RefreshConfigsFromConnector();
  bool OnLinkTrainingFailed();
  bool IsCommitDeferredUntilPowerOn() const {
    return defer_commits_until_power_on_;
  }
  bool IsSeamlessConfigAllowed(const HwcDisplayConfig &new_config) const;
  bool HasStagedPowerModeOn() const {
    return staged_power_mode_ == PowerMode::kOn &&
           !defer_commits_until_power_on_;
  }

  // Get the config representing the mode that has been committed to KMS.
  auto GetCurrentConfig() const -> const HwcDisplayConfig *;

  // Get the preferred config advertised by the connector.
  auto GetPreferredConfig() const -> const HwcDisplayConfig * {
    return GetConfig(configs_.preferred_config_id);
  }

  // Get the config that was last requested through SetActiveConfig and similar
  // functions. This may differ from the GetCurrentConfig if the config change
  // is queued up to take effect in the future.
  auto GetLastRequestedConfig() const -> const HwcDisplayConfig *;

  // Get the config that will be active during the next commit. If a config
  // change has been staged, it will be returned iff the scheduled time has
  // arrived. Otherwise the current config will be returned.
  const HwcDisplayConfig *GetNextConfig() const;

  // Set a config synchronously. If the requested config fails to be committed,
  // this will return with an error. Otherwise, the config will have been
  // committed to the kernel on successful return.
  ConfigError SetConfig(ConfigId config);

  // Queues a configuration change to take effect in the future. All queued
  // configurations are seamless.
  auto QueueConfig(ConfigId config, int64_t desired_time,
                   QueuedConfigTiming *out_timing) -> ConfigError;

  // Get the HwcDisplayConfig, or nullptr if none.
  auto GetConfig(ConfigId config_id) const -> const HwcDisplayConfig *;

  auto GetDisplayBoundsMm() const -> std::pair<int32_t, int32_t>;

  auto GetEdid() const -> const EdidWrapperUnique & {
    return edid_wrapper_;
  }

  // To be called after SetDisplayProperties. Returns an empty vector if the
  // requested layers have been validated, otherwise the vector describes
  // the requested composition type changes.
  using ChangedLayer = std::pair<ILayerId, CompositionType>;

  struct ValidateResult {
    // Layers whose composition type was changed my the HWC.
    std::vector<ChangedLayer> changed_layers;
    // Request the client to write transparent pixels where these layers would
    // be.
    std::vector<ILayerId> punch_out_layers;
  };
  auto ValidateStagedComposition() -> ValidateResult;

  // Mark previously validated properties as ready to present.
  auto AcceptValidatedComposition() -> void;

  using ReleaseFence = std::pair<ILayerId, SharedFd>;
  // Present previously staged properties, and return fences to indicate when
  // the new content has been presented, and when the previous buffers have
  // been released. If |desired_present_time| is set, ensure that the
  // composition is presented at the closest vsync to that requested time.
  // Otherwise, present immediately.
  auto PresentStagedComposition(std::optional<int64_t> desired_present_time,
                                SharedFd &out_present_fence,
                                std::vector<ReleaseFence> &out_release_fences)
      -> bool;

  // Get the edid bytes for this display. Return an empty vector on error.
  auto GetRawEdid() const -> std::vector<uint8_t>;

  // Returns the 8-bit hardware display port ID: bits [7:6] encode the KMS
  // DrmDevice ordinal (0..3) and bits [5:0] encode the per-device connector
  // port (0..63). Two bits (4 KMS display devices) are sufficient because
  // ResourceManager::Init() filters /dev/dri/card* via DrmDevice::IsKMSDev(),
  // counting only KMS-capable display controllers (skipping non-display DRM
  // nodes such as vgem, NPU, or compute/render-only cards), and target
  // platforms have at most 1-2 display controllers (e.g. a single SoC display
  // engine or iGPU + dGPU).
  //
  // Returns 0 when the display is in headless mode or is a writeback-backed
  // virtual display. This cannot collide with a physical display at port 0
  // because headless mode only exists when no physical display is connected,
  // and virtual displays are backed by writeback connectors that do not
  // represent physical display ports or expose EDID identification data.
  auto GetPort() const -> uint8_t;

  auto HasBacklight() const -> bool {
    return backlight_controller_ != nullptr;
  }

  void SetBacklightControllerForTesting(
      std::unique_ptr<BacklightController> controller) {
    backlight_controller_ = std::move(controller);
  }

  auto SetBrightness(float brightness, bool defer_backlight = false) -> bool;
  void SetBrightnessNits(float brightness_nits);
  auto GetMaxLuminance() const -> float;

  auto SetContentType(ContentType content_type) {
    content_type_ = content_type;
  }

  // Physical displays are either internal or external.
  auto GetDisplayType() const -> DisplayType;

  CommitStatusOr<AtomicCommitResult> ExecuteAtomicCommit(
      AtomicCommitArgs &a_args) const;

  AtomicCommitArgs CreateModesetCommit(
      const HwcDisplayConfig *config,
      const std::optional<LayerData> &modeset_layer);

  // Enable or disable vsync callbacks.
  void SetVsyncCallbacksEnabled(bool enabled);
  bool IsVsyncTimestampTrackingEnabled() const;

  bool GetDisplayEnabled() const;

  auto GetFrontendPrivateData() -> std::shared_ptr<FrontendDisplayBase> {
    return frontend_private_data_;
  }

  auto SetFrontendPrivateData(std::shared_ptr<FrontendDisplayBase> data) {
    frontend_private_data_ = std::move(data);
  }

  auto CreateLayer(ILayerId new_layer_id) -> bool;
  auto DestroyLayer(ILayerId layer_id) -> bool;

  auto GetColorModes() const -> std::vector<ColorMode>;
  auto GetRenderIntents(ColorMode color_mode) const
      -> std::vector<ui::RenderIntent>;
  void SetColorMode(ColorMode color_mode, ui::RenderIntent render_intent);

  void GetHdrCapabilities(std::vector<ui::Hdr> *types, float *max_luminance,
                          float *max_average_luminance,
                          float *min_luminance) const;

  auto IsHdcpPropertyPresent() -> bool;
  auto StartHdcp() -> bool;
  auto StopHdcp() -> bool;
  void InvalidateHdcpType1Cache();

  auto GetWritebackBufferAttributes() const
      -> std::optional<WritebackAttributes>;
  bool SetWritebackBuffer(const WritebackBuffer &buffer);
  SharedFd TakeWritebackBufferFence();

  auto GetDisplayDecorationSupport() const
      -> std::optional<DisplayDecorationSupport>;

  HwcLayer *get_layer(ILayerId layer) {
    auto it = layers_.find(layer);
    if (it == layers_.end())
      return nullptr;
    return &it->second;
  }

  auto layers() -> std::map<ILayerId, HwcLayer> & {
    return layers_;
  }

  auto layers() const -> const std::map<ILayerId, HwcLayer> & {
    return layers_;
  }

  const auto &GetPipe() const {
    return *pipeline_;
  }

  auto &GetPipe() {
    return *pipeline_;
  }

  size_t GetNumAvailablePlanes() const override;
  std::shared_ptr<BindingOwner<DrmPlane>> GetCursorPlane() const override;

  // Whether the GPU should be responsible for the client CTM. (GPU is never
  // responsible for render intent CTM).
  bool CtmByGpu() const override;

  bool ForcedScalingWithGpu() const override;

  bool UseColorPipeline() const override {
    return use_color_pipeline_;
  };

  bool HasHardwareColorTransform() const;

  bool SkipsClientColorTransform() const;

  const std::map<CompositionAttributes, CompositionStats> &comp_stats() const {
    return comp_stats_;
  }

  /* Headless mode required to keep SurfaceFlinger alive when all display are
   * disconnected, Without headless mode Android will continuously crash.
   * Only single internal (primary) display is required to be in HEADLESS mode
   * to prevent the crash. See:
   * https://source.android.com/devices/graphics/hotplug#handling-common-scenarios
   */
  bool IsInHeadlessMode() const {
    return !pipeline_;
  }

  void Deinit();
  void ResetClientState(bool reset_hdcp = true);

  const FlatteningController *GetFlatCon() const override {
    return flatcon_.get();
  }

  const HdcpController *GetHdcpController() const {
    return hdcpcon_.get();
  }

  auto GetClientLayer() -> HwcLayer & {
    return client_layer_;
  }

  const HwcLayer &GetClientLayer() const override {
    return client_layer_;
  }

  std::shared_ptr<HwcWriteback> GetWriteback() const override {
    return is_virtual_ ? nullptr : writeback_;
  }

  void SetVirtualDisplayResolution(uint16_t width, uint16_t height) {
    virtual_disp_width_ = width;
    virtual_disp_height_ = height;
  }

  auto getDisplayPhysicalOrientation() const -> std::optional<PanelOrientation>;

  bool NeedsClientLayerUpdate() const;

  std::pair<uint32_t, uint32_t> GetSize() const override;

  // Enable or disable the display.
  HwcDisplay::Error SetPowerMode(PowerMode mode);

  std::optional<AtomicCommitArgs> CreateModesetCommit(ConfigId config);

  // Update HwcDisplay state tracking to reflect what was committed in |a_args|.
  // This should be called after a successful commit.
  void ApplyCommitChanges(const AtomicCommitArgs &a_args);

  DisplayHandle GetHandle() const {
    return handle_;
  }

  BootAnimationState GetBootAnimationState() const {
    return boot_animation_state_;
  }

  void SetBootAnimationState(BootAnimationState state) {
    boot_animation_state_ = state;
  }

  // Retains an active early-boot-animation buffer guard until the first
  // subsequent client frame commit is retired, or the display powers off or
  // deinitializes.
  void SetDeferredBootAnimCleanup(std::shared_ptr<void> cleanup);

 private:
  friend struct HwcDisplayTest;

  void ClearDeferredBootAnimCleanup();
  void WaitAndClearDeferredBootAnimCleanup();
  bool HasPhysicalConnector() const;
  std::optional<bool> ProbeHdcpType1Support();
  void ResolvePendingHdcpContentType();

  bool IsDozeSupported() const;
  bool IsDozeSuspendSupported() const;
  bool IsSuspendSupported() const;

  void InitUseColorPipeline();
  void InitWcgSupported();
  void InitHdrSupported();
  void InitForcedColorMode();
  ColorMode GetDefaultColorMode() const;

  // Before CreateFrameUpdateCommit() can be called, it must be ensured that
  // the composition's internal states are up to date and ready to create an
  // AtomicCommitArgs.
  void PrepareCompositionForCommit(
      CompositionPlanner::ValidatedComposition &composition) const;

  // Create AtomicCommitArgs to commit at the next vsync. Returns nullopt if
  // such AtomicCommitArgs cannot be created due to lack of drm resources or
  // invalid HwcDisplay or HwcLayer state.
  // The caller must do a test commit on the returned args to ensure that the
  // hardware can perform the commit.
  // PrepareCompositionForCommit() must be called before this function to
  // ensure that the composition's internal states are up to date.
  std::optional<AtomicCommitArgs> CreateFrameUpdateCommit(
      const CompositionPlanner::ValidatedComposition &composition) const;

  // Creates a LayerToPlaneJoiningPlan for the given composition type map.
  std::unique_ptr<LayerToPlaneJoiningPlan> CreateLayerToPlaneJoiningPlan(
      const CompositionPlanner::CompositionTypeMap &composition_types,
      const std::vector<const HwcLayer *> &punch_out_layers) const;

  CommitStatus CommitStagedComposition(SharedFd &out_present_fence);

  // Sleep the current thread until |present_time| is closest to the next
  // expected vsync time.
  void WaitForPresentTime(int64_t present_time, uint32_t vsync_period_ns);

  uint32_t GetCurrentVsyncPeriodNs() const;
  void ClearStagedModeConfig();
  HwcDisplay::ConfigError SetBestInitialMode(
      const std::optional<HwcDisplayConfig> &prev_config);

  bool CanReuseLayerForModeset(uint32_t width, uint32_t height) const;
  std::optional<LayerData> FindFullScreenDeviceLayerForModeset(
      uint32_t width, uint32_t height) const;
  std::optional<LayerData> GetExistingModesetLayerData(uint32_t width,
                                                       uint32_t height) const;

  // Returns an existing on-screen layer if the display is active at the target
  // resolution, otherwise allocates a new modeset dumb buffer.
  std::optional<LayerData> GetModesetLayerData(
      const HwcDisplayConfig *new_config);

  // Seamless-tests all configs against the active config for future seamless
  // transitions and update the config groups.
  void SetConfigGroupsForActiveConfig();

  bool AllLayersClientComposited() const;
  bool AllLayersClientComposited(
      const CompositionPlanner::CompositionTypeMap &composition_types) const;
  bool ShouldApplyClientCtm(bool all_client_layers) const;

  void UpdateColorTransformMatrix();

  bool Init();

  void SetHdrHeadroom();
  void SetHdrOutputMetadata(const android::ColorSpace &color_gamut,
                            TransferFunction transfer_function);
  void SetOutputType(OutputType hdr_output_type);
  void FlushPendingBacklight(SharedFd present_fence = {});

  void LogModesOnHotplug();
  void LogConfigResult(const AtomicCommitArgs &args, bool success,
                       int64_t duration_ns) const;

  HwcDisplayConfigsGenerator configs_generator_;
  HwcDisplayConfigs configs_;
  ConfigId active_config_id_ = 0;

  DrmHwc *const hwc_;

  EdidWrapperUnique edid_wrapper_;

  int64_t staged_mode_change_time_{};
  std::optional<ConfigId> staged_mode_config_id_{};
  std::optional<PowerMode> staged_power_mode_{};
  bool link_recovery_modeset_required_ = false;
  bool requires_reprobe_on_power_on_ = false;
  bool defer_commits_until_power_on_ = false;
  bool clear_hdcp_on_next_commit_ = false;
  bool hdcp_desired_in_kms_ = false;
  std::optional<bool> hdcp_type1_supported_;

  std::shared_ptr<DrmDisplayPipeline> pipeline_;

  std::unique_ptr<FlatteningController> flatcon_;
  std::unique_ptr<HdcpController> hdcpcon_;

  std::unique_ptr<VSyncWorker> vsync_worker_;
  bool vsync_event_en_{};

  const DisplayHandle handle_;
  bool is_virtual_;
  std::atomic<BootAnimationState> boot_animation_state_{
      BootAnimationState::kInactive};
  std::shared_ptr<void> deferred_boot_anim_cleanup_;
  SharedFd deferred_boot_anim_retire_fence_;
  bool await_boot_anim_replacement_commit_ = false;

  std::map<ILayerId, HwcLayer> layers_;
  HwcLayer client_layer_;
  std::shared_ptr<HwcWriteback> writeback_;
  uint16_t virtual_disp_width_{};
  uint16_t virtual_disp_height_{};
  std::shared_ptr<const HalColorTransformMatrix>
      color_matrix_ = GetIdentityCtmPtr();
  std::shared_ptr<const HalColorTransformMatrix>
      client_color_matrix_ = GetIdentityCtmPtr();
  // ASSERTION: render_intent_matrix_ must never have offset.
  std::shared_ptr<const HalColorTransformMatrix>
      render_intent_matrix_ = GetIdentityCtmPtr();
  bool client_ctm_has_offset_ = false;
  ContentType content_type_ = ContentType::kNoData;
  HwcColorspace colorspace_{};
  ColorMode color_mode_{};
  TransferFunction transfer_func_{};
  int32_t min_bpc_{};
  std::shared_ptr<hdr_output_metadata> hdr_metadata_;
  float brightness_ = kBrightnessUnset;
  std::optional<float> pending_backlight_brightness_;
  std::optional<float> brightness_nits_;
  float hdr_headroom_{};

  bool has_wcg_support_ = false;
  bool has_hdr_support_ = false;
  bool use_color_pipeline_ = false;
  std::optional<ColorMode> forced_color_mode_;

  // Most recent result of ValidateStagedComposition. Must be kept alive until
  // the composition is committed.
  std::optional<CompositionPlanner::ValidatedComposition>
      validated_composition_ = std::nullopt;

  uint32_t frame_no_ = 0;
  std::map<CompositionAttributes, CompositionStats> comp_stats_{};

  std::shared_ptr<FrontendDisplayBase> frontend_private_data_;

  std::unique_ptr<DisplayHotplugConnectModeDetectedAtomReporter>
      display_mode_reporter_;
  std::unique_ptr<DisplayConfigurationResultReporter> config_result_reporter_;

  std::unique_ptr<BacklightController> backlight_controller_;

  PresentedCompositionCache last_presented_composition_;
};

}  // namespace android::drm_hwcomposer
