/*
 * Copyright (C) 2023 The Android Open Source Project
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

#include <android-base/thread_annotations.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>

#include "compositor/DisplayInfo.h"
#include "drm/ResourceManager.h"
#include "hwc/HwcDisplay.h"
#include "hwc/HwcDisplayConfigs.h"
#include "stats/DisplayRefreshRatesChangedAtomReporter.h"
#include "stats/Stats.h"
#include "utils/Threading.h"

namespace android::drm_hwcomposer {

struct DrmDisplayPipeline;
class EarlyBootAnimation;

class DrmHwc : public PipelineToFrontendBindingInterface, public StatsProvider {
 public:
  DrmHwc();
  ~DrmHwc() override;

  // Enum for Display status: Connected, Disconnected, Link Training Failed,
  // Incompatible Cable
  enum DisplayStatus {
    kDisconnected,
    kConnected,
    kLinkTrainingFailed,
    kIncompatibleCable,
  };

  // Client Callback functions.:
  // Check if an active client callback is registered for event delivery.
  [[nodiscard]] virtual bool HasCallback() const = 0;
  virtual void SendVsyncEventToClient(DisplayHandle display_handle,
                                      int64_t timestamp,
                                      uint32_t vsync_period) const = 0;
  virtual void SendVsyncPeriodTimingChangedEventToClient(
      DisplayHandle display_handle, int64_t timestamp) const = 0;
  virtual void SendRefreshEventToClient(DisplayHandle display_handle) = 0;
  virtual void SendHotplugEventToClient(DisplayHandle display_handle,
                                        enum DisplayStatus display_status) = 0;
  virtual void SendHdcpLevelsChangedEventToClient(
      DisplayHandle display_handle,
      std::optional<enum HdcpContentType> current_hdcp_level) = 0;

  virtual void PrepareExplicitHdcpStart(
      [[maybe_unused]] DisplayHandle display_handle) {
  }

  // StatsProvider:
  auto PullCompositionStats()
      -> std::map<CompositionAttributes, CompositionStats> override;
  auto PullActiveDisplayCounts() -> ActiveDisplayCounts override;

  std::string DumpState() EXCLUDES(displays_mutex_);

  // Virtual Display functions.
  std::optional<DisplayHandle> CreateVirtualDisplay(uint32_t width,
                                                    uint32_t height)
      EXCLUDES(displays_mutex_);
  bool DestroyVirtualDisplay(DisplayHandle display_handle)
      EXCLUDES(displays_mutex_);
  uint32_t GetMaxVirtualDisplayCount();

  using ConstDisplay = SharedScopeLockedResource<const HwcDisplay>;
  using MutableDisplay = UniqueScopeLockedResource<HwcDisplay>;

  // HwcDisplay getters that wrap the display with a scope-locked mutex.
  std::optional<ConstDisplay> GetConstDisplay(
      DisplayHandle display_handle) const EXCLUDES(displays_mutex_);
  std::optional<MutableDisplay> GetMutableDisplay(DisplayHandle display_handle)
      EXCLUDES(displays_mutex_);

  std::vector<DisplayHandle> GetDisplayHandles() const
      EXCLUDES(displays_mutex_);

  auto &GetResMan() {
    return resource_manager_;
  }

  void ScheduleHotplugEvent(DisplayHandle display_handle,
                            enum DisplayStatus display_status) {
    hotplug_event_queue_.Add(display_handle, display_status);
  }

  void DetachClient(bool had_callback) EXCLUDES(displays_mutex_);
  bool AttachClient() EXCLUDES(displays_mutex_);
  void ReplayHotplugHdcpStatus() EXCLUDES(displays_mutex_);

  // PipelineToFrontendBindingInterface
  bool BindDisplay(std::shared_ptr<DrmDisplayPipeline> pipeline) override;
  bool UnbindDisplay(std::shared_ptr<DrmDisplayPipeline> pipeline) override;
  bool ReplaceDisplay(
      std::shared_ptr<DrmDisplayPipeline> old_pipeline,
      std::shared_ptr<DrmDisplayPipeline> new_pipeline) override;
  void FinalizeDisplayBinding() override;
  void DeinitDisplays() override;
  void FlushHotplugEvents() override;
  [[nodiscard]] bool IsEarlyBootAnimationActive() const override;

  // Notify Display Link Status
  void NotifyDisplayLinkStatus(
      std::shared_ptr<DrmDisplayPipeline> pipeline) override;
  void NotifyIncompatibleCable() override;
  void NotifyDisplayConnected(
      std::shared_ptr<DrmDisplayPipeline> pipeline) override;

  // Notify HDCP Termination from kernel Uevents
  void NotifyHdcpTermination(
      std::shared_ptr<DrmDisplayPipeline> pipeline) override;

  // Should be done for all successful modesets (full and seamless).
  void QueueLogRefreshRateChanges();

  struct DesiredDisplayConfig {
    DisplayHandle display_id;
    ConfigId config_id;
    bool seamless;
  };

  HwcDisplay::ConfigError SetActiveConfigs(
      const std::vector<DesiredDisplayConfig> &desired_configs)
      EXCLUDES(displays_mutex_);

  enum class StartHdcpResult {
    kSuccess,
    kDisplayNotFound,
    kNotSupported,  // HwcDisplay::StartHdcp() returned false.
  };

  // Handles a client request to start HDCP on |display_handle|. For MST
  // displays, also starts HDCP on the other connected displays that share the
  // same physical port.
  // Note: StartHdcp() locks GetMainLock() internally.
  StartHdcpResult StartHdcp(DisplayHandle display_handle)
      EXCLUDES(displays_mutex_);

  bool InitEarlyBootAnimation(HwcDisplay *display);
  void AbortEarlyBootAnimation();
  void StartEarlyBootAnimation() EXCLUDES(displays_mutex_);
  // Stops active EarlyBootAnimation playback and flushes any hotplug events
  // deferred during playback. Must not be called while holding GetMainLock(),
  // hotplug_mutex_, or displays_mutex_.
  void WaitForCompletionAndStopEarlyBootAnimation() EXCLUDES(displays_mutex_);
  void StopEarlyBootAnimation() EXCLUDES(displays_mutex_);

 private:
  friend struct DrmHwcTest;

  // HwcDisplay getters that require the caller to already hold a lock.
  const HwcDisplay *GetConstDisplayLocked(DisplayHandle display_handle) const
      REQUIRES_SHARED(displays_mutex_) {
    const auto it = displays_.find(display_handle);
    return it == displays_.end() ? nullptr : it->second.get();
  }

  HwcDisplay *GetMutableDisplayLocked(DisplayHandle display_handle)
      REQUIRES(displays_mutex_) {
    const auto it = displays_.find(display_handle);
    return it == displays_.end() ? nullptr : it->second.get();
  }

  void LogRefreshRateChanges() EXCLUDES(displays_mutex_);

  // Starts HDCP on a newly bound or replaced display if an MST sibling already
  // has an active session or if the default hotplug policy allows it.
  void MaybeStartHdcpOnHotplug(HwcDisplay &display) REQUIRES(displays_mutex_);

  // The private implementation of BindDisplay(), UnbindDisplay(), and
  // ReplaceDisplay(). The caller must hold displays_mutex_ already.
  bool BindDisplayLocked(const std::shared_ptr<DrmDisplayPipeline> &pipeline)
      REQUIRES(displays_mutex_);
  bool UnbindDisplayLocked(const std::shared_ptr<DrmDisplayPipeline> &pipeline)
      REQUIRES(displays_mutex_);
  bool ReplaceDisplayLocked(
      const std::shared_ptr<DrmDisplayPipeline> &old_pipeline,
      const std::shared_ptr<DrmDisplayPipeline> &new_pipeline)
      REQUIRES(displays_mutex_);

  // An additional layer to isolate the critical region for invoking hotplug
  // event callbacks from the main mutex.
  class HotplugEventQueue {
   public:
    using Events = std::vector<std::pair<DisplayHandle, DisplayStatus>>;

    void Add(DisplayHandle display_handle, DisplayStatus display_status);
    void PrependConnected(const std::vector<DisplayHandle> &handles);
    Events RetrieveAndFlush();

   private:
    Events events_ GUARDED_BY(mutex_);
    std::mutex mutex_;
  };

  ResourceManager resource_manager_;

  // Protects displays_, display_handles_, last_display_handle_, and all
  // displays in displays_.
  mutable std::shared_mutex displays_mutex_;
  std::map<DisplayHandle, std::unique_ptr<HwcDisplay>> displays_
      GUARDED_BY(displays_mutex_);
  std::map<std::shared_ptr<DrmDisplayPipeline>, DisplayHandle> display_handles_
      GUARDED_BY(displays_mutex_);
  DisplayHandle last_display_handle_ GUARDED_BY(displays_mutex_) =
      kPrimaryDisplay;

  HotplugEventQueue hotplug_event_queue_;
  std::vector<DisplayHandle> displays_for_removal_list_;

  bool IsHotplugHdcpDisplay(const HwcDisplay &display) const;
  std::vector<HwcDisplay *> GetMstSiblings(
      const DrmDisplayPipeline &pipeline) const REQUIRES(displays_mutex_);
  bool HasActiveMstSiblingHdcp(const HwcDisplay &display) const
      REQUIRES(displays_mutex_);
  void InvalidateMstHdcpType1CacheForPipeline(
      const DrmDisplayPipeline &pipeline) REQUIRES(displays_mutex_);

  // Outer lock acquired before GetMainLock() (dump_mutex_ -> GetMainLock()).
  std::mutex dump_mutex_;
  StatsTracker dump_stats_tracker_ GUARDED_BY(dump_mutex_);

  std::unique_ptr<DisplayRefreshRatesChangedAtomReporter>
      refresh_rates_reporter_;
  // TODO: Generalize this queue to cover more events.
  ThreadedTaskQueue refresh_rates_reporter_queue_;

  bool hdcp_on_hotplug_enabled_{};
  bool needs_hotplug_replay_ = false;
  bool needs_hdcp_replay_ = false;
  std::unique_ptr<EarlyBootAnimation> boot_animation_;
  std::atomic<HwcDisplay *> boot_animation_display_{nullptr};
  std::atomic<bool> early_boot_animation_active_{false};
};

}  // namespace android::drm_hwcomposer
