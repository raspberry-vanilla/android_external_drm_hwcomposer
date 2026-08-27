/*
 * Copyright (C) 2024 The Android Open Source Project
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

#include "DrmHwc.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "compositor/DisplayInfo.h"
#include "compositor/HdcpController.h"
#include "drm/AtomicStateManager.h"
#include "drm/CommitStatus.h"
#include "drm/DrmConnector.h"
#include "drm/DrmDevice.h"
#include "drm/DrmDisplayPipeline.h"
#include "early_animation/EarlyBootAnimation.h"
#include "hwc/HwcDisplay.h"
#include "hwc/HwcDisplayConfigs.h"
#include "stats/DisplayRefreshRatesChangedAtomReporter.h"
#include "stats/Stats.h"
#include "utils/Threading.h"
#include "utils/log.h"
#include "utils/properties.h"

namespace android::drm_hwcomposer {

namespace {
// Helper functions for implementing dumpsys support.
std::string DumpStats(const CompositionStats &stats) {
  if (stats.total_pixops == 0)
    return "No stats yet";

  // NOLINTNEXTLINE(readability-magic-numbers)
  auto ratio = 1.0 - (double(stats.gpu_pixops) / double(stats.total_pixops));

  std::stringstream ss;
  ss << " Total frames count: " << stats.total_frames << "\n"
     << " Failed cursor test commit frames: "
     << stats.failed_kms_cursor_validate << "\n"
     << " Failed to test commit frames: " << stats.failed_kms_validate << "\n"
     << " Failed to commit frames: " << stats.failed_kms_present << "\n"
     << ((stats.failed_kms_present > 0)
             ? " !!! Internal failure, FIX it please\n"
             : "")
     << " Flattened frames: " << stats.frames_flattened << "\n"
     << " Cursor plane frames: " << stats.cursor_plane_frames << "\n"
     << " Pixel operations (free units) : [TOTAL: " << stats.total_pixops
     << " / GPU: " << stats.gpu_pixops << "]\n"
     << " Composition efficiency: " << ratio;
  return ss.str();
}

std::string DumpDisplayStats(const HwcDisplay *display,
                             const CompositionStats &stats,
                             const CompositionStats &delta) {
  std::stringstream ss;
  ss << "- Display on: " << display->GetDisplayName() << "\n"
     << "Statistics since system boot:\n"
     << DumpStats(stats) << "\n\n"
     << "Statistics since last dumpsys request:\n"
     << DumpStats(delta) << "\n\n";
  auto dump_state = display->Dump();
  if (!dump_state.empty()) {
    ss << dump_state << "\n";
  }
  return ss.str();
}
}  // namespace

DrmHwc::DrmHwc()
    : resource_manager_(this),
      dump_stats_tracker_(this),
      refresh_rates_reporter_(DisplayRefreshRatesChangedAtomReporter::Create()),
      refresh_rates_reporter_queue_(),
      hdcp_on_hotplug_enabled_(Properties::EnableHdcpOnHotplug()) {
}

DrmHwc::~DrmHwc() = default;

/* Must be called after every display attach/detach cycle */
void DrmHwc::FinalizeDisplayBinding() {
  std::scoped_lock lock(displays_mutex_);

  if (displays_.count(kPrimaryDisplay) == 0) {
    /* Primary display MUST always exist */
    ALOGI("No pipelines available. Creating null-display for headless mode");

    constexpr const bool kNotVirtual = false;
    auto new_display = std::make_unique<HwcDisplay>(kPrimaryDisplay,
                                                    kNotVirtual, this);
    new_display->SetPipeline({});  // Initializes null-display
    displays_.emplace(kPrimaryDisplay, std::move(new_display));
  }

  if (displays_[kPrimaryDisplay]->IsInHeadlessMode() &&
      !display_handles_.empty()) {
    /* Reattach first secondary display to take place of the primary */
    auto pipe = display_handles_.begin()->first;
    ALOGI("Primary display was disconnected, reattaching '%s' as new primary",
          pipe->connector->Get()->GetName().c_str());
    UnbindDisplayLocked(pipe);
    BindDisplayLocked(pipe);
  }

  for (auto handle : displays_for_removal_list_) {
    displays_.erase(handle);
  }
  displays_for_removal_list_.clear();
}

void DrmHwc::FlushHotplugEvents() {
  // Preserve events in case of asynchronous hotplugs while a client hasn't been
  // loaded yet.
  if (!HasCallback()) {
    return;
  }
  auto events = hotplug_event_queue_.RetrieveAndFlush();
  // Pass 1: Dispatch all kDisconnected events first so SurfaceFlinger retires
  // old display handles and active port entries before processing new connects.
  for (const auto &[handle, status] : events) {
    if (status == DisplayStatus::kDisconnected) {
      SendHotplugEventToClient(handle, status);
    }
  }
  // Pass 2: Dispatch kConnected (and link training failure) events after all
  // disconnects have been delivered.
  for (const auto &[handle, status] : events) {
    if (status != DisplayStatus::kDisconnected) {
      SendHotplugEventToClient(handle, status);
    }
  }
}

bool DrmHwc::BindDisplay(std::shared_ptr<DrmDisplayPipeline> pipeline) {
  std::scoped_lock lock(displays_mutex_);
  return BindDisplayLocked(pipeline);
}

bool DrmHwc::UnbindDisplay(std::shared_ptr<DrmDisplayPipeline> pipeline) {
  std::scoped_lock lock(displays_mutex_);
  return UnbindDisplayLocked(pipeline);
}

bool DrmHwc::BindDisplayLocked(
    const std::shared_ptr<DrmDisplayPipeline> &pipeline) {
  if (display_handles_.count(pipeline) != 0) {
    ALOGE("%s, pipeline is already used by another display, FIXME!!!: %p",
          __func__, pipeline.get());
    return false;
  }

  uint32_t disp_handle = kPrimaryDisplay;

  if (displays_.count(kPrimaryDisplay) != 0 &&
      !displays_[kPrimaryDisplay]->IsInHeadlessMode()) {
    disp_handle = ++last_display_handle_;
  }

  if (displays_.count(disp_handle) == 0) {
    auto disp = std::make_unique<HwcDisplay>(disp_handle,
                                             /* is_virtual */ false, this);
    displays_.emplace(disp_handle, std::move(disp));
  }

  ALOGI("Attaching pipeline '%s' to the display #%d%s",
        pipeline->connector->Get()->GetName().c_str(), (int)disp_handle,
        disp_handle == kPrimaryDisplay ? " (Primary)" : "");

  auto &display = *displays_[disp_handle];
  if (!display.SetPipeline(pipeline)) {
    // Remove the uninitialized external HwcDisplay entry so it is not exposed
    // to SurfaceFlinger; kPrimaryDisplay is retained because SetPipeline()
    // falls back to headless mode on handle 0.
    if (disp_handle != kPrimaryDisplay) {
      displays_.erase(disp_handle);
    }
    return false;
  }
  display_handles_[pipeline] = disp_handle;
  InvalidateMstHdcpType1CacheForPipeline(*pipeline);

  MaybeStartHdcpOnHotplug(display);

  return true;
}

bool DrmHwc::UnbindDisplayLocked(
    const std::shared_ptr<DrmDisplayPipeline> &pipeline) {
  if (display_handles_.count(pipeline) == 0) {
    ALOGE("%s, can't find the display, pipeline: %p", __func__, pipeline.get());
    return false;
  }
  auto handle = display_handles_[pipeline];
  display_handles_.erase(pipeline);

  ALOGI("Detaching the pipeline '%s' from the display #%i%s",
        pipeline->connector->Get()->GetName().c_str(), (int)handle,
        handle == kPrimaryDisplay ? " (Primary)" : "");

  if (displays_.count(handle) == 0) {
    ALOGE("%s, can't find the display, handle: %" PRIu64, __func__, handle);
    return false;
  }
  displays_[handle]->SetPipeline({});
  InvalidateMstHdcpType1CacheForPipeline(*pipeline);

  /* Defer destruction of the display until after the hotplug event is sent. */
  if (handle != kPrimaryDisplay) {
    displays_for_removal_list_.emplace_back(handle);
  }
  return true;
}

bool DrmHwc::ReplaceDisplay(std::shared_ptr<DrmDisplayPipeline> old_pipeline,
                            std::shared_ptr<DrmDisplayPipeline> new_pipeline) {
  std::scoped_lock lock(displays_mutex_);
  return ReplaceDisplayLocked(old_pipeline, new_pipeline);
}

bool DrmHwc::ReplaceDisplayLocked(
    const std::shared_ptr<DrmDisplayPipeline> &old_pipeline,
    const std::shared_ptr<DrmDisplayPipeline> &new_pipeline) {
  if (display_handles_.count(old_pipeline) == 0) {
    ALOGE("%s, can't find the display for old pipeline: %p", __func__,
          old_pipeline.get());
    return false;
  }
  if (display_handles_.count(new_pipeline) != 0) {
    ALOGE("%s, new pipeline is already used by another display: %p", __func__,
          new_pipeline.get());
    return false;
  }

  auto handle = display_handles_[old_pipeline];
  if (displays_.count(handle) == 0) {
    ALOGE("%s, can't find the display, handle: %" PRIu64, __func__, handle);
    return false;
  }

  ALOGI("Replacing pipeline '%s' with '%s' on the display #%" PRIu64 "%s",
        old_pipeline->connector->Get()->GetName().c_str(),
        new_pipeline->connector->Get()->GetName().c_str(), handle,
        handle == kPrimaryDisplay ? " (Primary)" : "");

  if (!displays_[handle]->SetPipeline(new_pipeline)) {
    return false;
  }

  display_handles_.erase(old_pipeline);
  display_handles_[new_pipeline] = handle;
  InvalidateMstHdcpType1CacheForPipeline(*old_pipeline);
  InvalidateMstHdcpType1CacheForPipeline(*new_pipeline);

  MaybeStartHdcpOnHotplug(*displays_[handle]);

  return true;
}

void DrmHwc::NotifyDisplayLinkStatus(
    std::shared_ptr<DrmDisplayPipeline> pipeline) {
  std::scoped_lock lock(displays_mutex_);

  const auto itr_handle = display_handles_.find(pipeline);
  if (itr_handle == display_handles_.end()) {
    ALOGE("%s, can't find the display, pipeline: %p", __func__, pipeline.get());
    return;
  }
  const DisplayHandle handle = itr_handle->second;
  auto *display = GetMutableDisplayLocked(handle);
  if (display != nullptr && !display->OnLinkTrainingFailed()) {
    ScheduleHotplugEvent(handle, DisplayStatus::kIncompatibleCable);
  } else {
    ScheduleHotplugEvent(handle, DisplayStatus::kLinkTrainingFailed);
  }
}

void DrmHwc::NotifyIncompatibleCable() {
  ScheduleHotplugEvent(kPrimaryDisplay, DisplayStatus::kIncompatibleCable);
}

void DrmHwc::NotifyDisplayConnected(
    std::shared_ptr<DrmDisplayPipeline> pipeline) {
  std::scoped_lock lock(displays_mutex_);

  auto it = display_handles_.find(pipeline);
  if (it == display_handles_.end()) {
    return;
  }
  auto *display = GetMutableDisplayLocked(it->second);
  if (display != nullptr && !display->GetDisplayEnabled() &&
      display->HasStagedPowerModeOn()) {
    display->SetPowerMode(HwcDisplay::PowerMode::kOn);
  }
}

void DrmHwc::NotifyHdcpTermination(
    std::shared_ptr<DrmDisplayPipeline> pipeline) {
  std::scoped_lock lock(displays_mutex_);

  const auto itr_handle = display_handles_.find(pipeline);
  if (itr_handle == display_handles_.end()) {
    ALOGE("%s, can't find the display, pipeline: %p", __func__, pipeline.get());
    return;
  }

  const auto handle = itr_handle->second;
  const auto itr_display = displays_.find(handle);
  if (itr_display == displays_.end()) {
    ALOGE("%s, can't find the display, handle: %" PRIu64, __func__, handle);
    return;
  }

  HwcDisplay *display = itr_display->second.get();
  if (display == nullptr) {
    ALOGE("%s, display is null for handle: %" PRIu64, __func__, handle);
    return;
  }

  // Trigger HwcDisplay to terminate HDCP negotiation only if it was previously
  // enabled.
  if (!display->StopHdcp()) {
    ALOGI("%s, StopHdcp() failed for display: %" PRIu64, __func__, handle);
  }
}

void DrmHwc::QueueLogRefreshRateChanges() {
  refresh_rates_reporter_queue_.Add([this]() { LogRefreshRateChanges(); });
}

DrmHwc::StartHdcpResult DrmHwc::StartHdcp(DisplayHandle display_handle) {
  std::scoped_lock lock(resource_manager_.GetMainLock());
  std::scoped_lock display_lock(displays_mutex_);

  HwcDisplay *display = GetMutableDisplayLocked(display_handle);
  if (display == nullptr) {
    return StartHdcpResult::kDisplayNotFound;
  }

  PrepareExplicitHdcpStart(display_handle);

  bool success = display->StartHdcp();
  if (!success) {
    return StartHdcpResult::kNotSupported;
  }

  /* Request to start HDCP on MST displays should be propagated to all other
   * MST displays as well.
   */
  if (!display->IsInHeadlessMode()) {
    for (HwcDisplay *sibling : GetMstSiblings(display->GetPipe())) {
      const DisplayHandle sibling_handle = sibling->GetHandle();
      ALOGI("Propagating HDCP start to MST display with handle: %" PRIu64,
            sibling_handle);
      PrepareExplicitHdcpStart(sibling_handle);
      success &= sibling->StartHdcp();
    }
  }

  return success ? StartHdcpResult::kSuccess : StartHdcpResult::kNotSupported;
}

void DrmHwc::MaybeStartHdcpOnHotplug(HwcDisplay &display) {
  const DisplayHandle display_handle = display.GetHandle();
  if (HasActiveMstSiblingHdcp(display)) {
    ALOGI(
        "Propagating active MST HDCP session to hotplugged display handle: "
        "%" PRIu64,
        display_handle);
    PrepareExplicitHdcpStart(display_handle);
    if (!display.StartHdcp()) {
      ALOGI("%s, StartHdcp() not supported for MST display: %" PRIu64, __func__,
            display_handle);
    }
    return;
  }

  if (!hdcp_on_hotplug_enabled_ || display.IsInHeadlessMode()) {
    return;
  }

  const auto &pipeline = display.GetPipe();
  if (pipeline.connector && pipeline.connector->Get() != nullptr &&
      (pipeline.connector->Get()->IsInternal() ||
       pipeline.connector->Get()->IsMst())) {
    ALOGI(
        "%s, skipping default HDCP enabling for internal or MST display "
        "handle: "
        "%" PRIu64,
        __func__, display_handle);
    return;
  }

  if (!display.StartHdcp()) {
    ALOGI(
        "%s, StartHdcp() requested by default not supported for display: "
        "%" PRIu64,
        __func__, display_handle);
  }
}

bool DrmHwc::IsHotplugHdcpDisplay(const HwcDisplay &display) const {
  if (!hdcp_on_hotplug_enabled_ || display.IsInHeadlessMode()) {
    return false;
  }
  const auto &pipeline = display.GetPipe();
  return pipeline.connector != nullptr &&
         pipeline.connector->Get() != nullptr &&
         !pipeline.connector->Get()->IsInternal() &&
         !pipeline.connector->Get()->IsMst();
}

std::vector<HwcDisplay *> DrmHwc::GetMstSiblings(
    const DrmDisplayPipeline &pipeline) const {
  auto *connector = pipeline.connector ? pipeline.connector->Get() : nullptr;
  if (connector == nullptr || !connector->IsMst()) {
    return {};
  }
  const auto base_id = connector->GetPhysicalPortBaseId();
  if (!base_id.has_value()) {
    return {};
  }
  std::vector<HwcDisplay *> siblings;
  for (const auto &[_, other_display] : displays_) {
    if (!other_display || other_display->IsInHeadlessMode()) {
      continue;
    }
    const auto &other_pipe = other_display->GetPipe();
    if (&other_pipe == &pipeline || other_pipe.device != pipeline.device) {
      continue;
    }
    auto *other_connector = other_pipe.connector ? other_pipe.connector->Get()
                                                 : nullptr;
    if (other_connector != nullptr && other_connector->IsConnected() &&
        other_connector->IsMst() &&
        other_connector->GetPhysicalPortBaseId() == base_id) {
      siblings.push_back(other_display.get());
    }
  }
  return siblings;
}

bool DrmHwc::HasActiveMstSiblingHdcp(const HwcDisplay &display) const {
  if (display.IsInHeadlessMode()) {
    return false;
  }
  for (const HwcDisplay *sibling : GetMstSiblings(display.GetPipe())) {
    const auto *hdcp = sibling->GetHdcpController();
    if (hdcp == nullptr) {
      continue;
    }
    switch (hdcp->GetHdcpState()) {
      case HdcpController::HdcpState::kDesired:
      case HdcpController::HdcpState::kRequested:
      case HdcpController::HdcpState::kRetry:
      case HdcpController::HdcpState::kEnabled:
        return true;
      case HdcpController::HdcpState::kUndesired:
      case HdcpController::HdcpState::kInfeasible:
      case HdcpController::HdcpState::kThreadExit:
        break;
    }
  }
  return false;
}

void DrmHwc::InvalidateMstHdcpType1CacheForPipeline(
    const DrmDisplayPipeline &pipeline) {
  for (HwcDisplay *sibling : GetMstSiblings(pipeline)) {
    sibling->InvalidateHdcpType1Cache();
  }
}

void DrmHwc::DetachClient(bool had_callback) {
  if (had_callback) {
    needs_hotplug_replay_ = true;
  }
  needs_hdcp_replay_ = false;

  std::vector<DisplayHandle> virtual_handles;
  {
    std::scoped_lock lock(displays_mutex_);
    for (const auto &[handle, display] : displays_) {
      if (display->GetDisplayType() == HwcDisplay::DisplayType::kVirtual) {
        virtual_handles.push_back(handle);
      }
    }
  }
  for (DisplayHandle handle : virtual_handles) {
    DestroyVirtualDisplay(handle);
  }
  {
    std::scoped_lock lock(displays_mutex_);
    for (auto &[_, display] : displays_) {
      display->ResetClientState(!IsHotplugHdcpDisplay(*display));
    }
  }
}

bool DrmHwc::AttachClient() {
  // Only replay connected displays after a prior client detached from this
  // live DrmHwc instance; the initial client consumes the boot queue from
  // ResourceManager::Init() directly so link-status error ordering is
  // preserved.
  if (!needs_hotplug_replay_) {
    return false;
  }
  needs_hotplug_replay_ = false;
  if (!resource_manager_.IsInitialized()) {
    return true;
  }
  needs_hdcp_replay_ = true;

  std::scoped_lock lock(displays_mutex_);

  std::vector<DisplayHandle> connected_handles;
  for (const auto &[handle, display] : displays_) {
    if (display->GetDisplayType() != HwcDisplay::DisplayType::kVirtual &&
        (!display->IsInHeadlessMode() || handle == kPrimaryDisplay)) {
      connected_handles.push_back(handle);
    }
  }
  hotplug_event_queue_.PrependConnected(connected_handles);
  return true;
}

void DrmHwc::ReplayHotplugHdcpStatus() {
  if (!HasCallback()) {
    return;
  }
  std::vector<std::pair<DisplayHandle, std::optional<HdcpContentType>>>
      notifications;
  std::vector<DisplayHandle> retry_refresh_handles;
  {
    std::scoped_lock lock(resource_manager_.GetMainLock());
    if (!needs_hdcp_replay_) {
      return;
    }
    needs_hdcp_replay_ = false;

    std::scoped_lock display_lock(displays_mutex_);
    for (const auto &[handle, display] : displays_) {
      if (!IsHotplugHdcpDisplay(*display) ||
          display->GetHdcpController() == nullptr) {
        continue;
      }
      const auto *hdcp = display->GetHdcpController();
      std::optional<HdcpContentType> level;
      if (hdcp->GetSettledNotification(&level)) {
        notifications.emplace_back(handle, level);
      } else if (hdcp->GetHdcpState() == HdcpController::HdcpState::kRetry) {
        retry_refresh_handles.push_back(handle);
      }
    }
  }
  for (const auto &[handle, level] : notifications) {
    SendHdcpLevelsChangedEventToClient(handle, level);
  }
  for (DisplayHandle handle : retry_refresh_handles) {
    SendRefreshEventToClient(handle);
  }
}

std::optional<DisplayHandle> DrmHwc::CreateVirtualDisplay(uint32_t width,
                                                          uint32_t height) {
  ALOGI("Creating virtual display %dx%d", width, height);

  auto virtual_pipeline = resource_manager_.GetVirtualDisplayPipeline();
  if (!virtual_pipeline)
    return std::nullopt;

  // Note: IILE
  const DisplayHandle new_display_handle = [this]() {
    std::scoped_lock lock(displays_mutex_);
    return ++last_display_handle_;
  }();

  constexpr const bool kIsVirtual = true;
  auto disp = std::make_unique<HwcDisplay>(new_display_handle, kIsVirtual,
                                           this);
  disp->SetVirtualDisplayResolution(width, height);
  disp->SetPipeline(virtual_pipeline);
  {
    std::scoped_lock lock(displays_mutex_);
    displays_.emplace(new_display_handle, std::move(disp));
  }
  return new_display_handle;
}

bool DrmHwc::DestroyVirtualDisplay(DisplayHandle display) {
  ALOGI("Destroying virtual display %" PRIu64, display);

  std::scoped_lock lock(displays_mutex_);

  const auto itr = displays_.find(display);
  if (itr == displays_.end()) {
    ALOGE("Trying to destroy non-existent display %" PRIu64, display);
    return false;
  }
  if (itr->second->GetDisplayType() != HwcDisplay::DisplayType::kVirtual) {
    ALOGE("Trying to destroy non-virtual display %" PRIu64, display);
    return false;
  }

  itr->second->SetPipeline({});
  displays_.erase(itr);
  return true;
}

auto DrmHwc::PullCompositionStats()
    -> std::map<CompositionAttributes, CompositionStats> {
  std::map<CompositionAttributes, CompositionStats> stats;

  AnnotatedSharedScopedLock lock(displays_mutex_);
  for (const auto &[display_handle, display] : displays_) {
    stats.insert(display->comp_stats().begin(), display->comp_stats().end());
  }
  return stats;
}

auto DrmHwc::PullActiveDisplayCounts() -> ActiveDisplayCounts {
  ActiveDisplayCounts counts;

  std::scoped_lock lock(resource_manager_.GetMainLock());
  AnnotatedSharedScopedLock display_lock(displays_mutex_);
  for (const auto &[_, display] : displays_) {
    if (!display->GetDisplayEnabled()) {
      continue;
    }

    const HwcDisplay::DisplayType display_type = display->GetDisplayType();
    if (display_type == HwcDisplay::DisplayType::kVirtual) {
      counts.num_virtual_displays++;
    } else {
      counts.num_active_physical_displays++;
      if (display_type == HwcDisplay::DisplayType::kExternal) {
        counts.num_active_external_displays++;
      }
    }
  }
  return counts;
}

std::string DrmHwc::DumpState() {
  std::scoped_lock dump_lock(dump_mutex_);
  std::stringstream output;

  output << "-- drm_hwcomposer --\n\n";

  std::map<DisplayHandle, std::pair<CompositionStats, CompositionStats>>
      total_stats;
  const auto callback = [&total_stats](const CompositionAttributes &attributes,
                                       const CompositionStats &cumulative,
                                       const CompositionStats &delta) {
    auto it = total_stats.find(attributes.display_handle);
    if (it == total_stats.end()) {
      total_stats.emplace(attributes.display_handle,
                          std::make_pair(CompositionStats{},
                                         CompositionStats{}));
      it = total_stats.find(attributes.display_handle);
    }
    auto &[total_cumulative, total_delta] = it->second;
    total_cumulative += cumulative;
    total_delta += delta;
  };
  dump_stats_tracker_.ReportCompositionStats(callback);

  {
    std::scoped_lock lock(resource_manager_.GetMainLock());
    AnnotatedSharedScopedLock display_lock(displays_mutex_);
    for (const auto &[display_handle, display_stats] : total_stats) {
      const auto *display = GetConstDisplayLocked(display_handle);
      ALOGE_IF(display == nullptr, "Display %" PRIu64 " not found",
               display_handle);
      if (display != nullptr) {
        output << DumpDisplayStats(display, display_stats.first,
                                   display_stats.second);
      }
    }
  }
  return output.str();
}

uint32_t DrmHwc::GetMaxVirtualDisplayCount() {
  /* Virtual display is an experimental feature.
   * Unless explicitly set to true, return 0 for no support.
   */
  if (!Properties::EnableVirtualDisplay()) {
    return 0;
  }

  auto writeback_count = resource_manager_.GetWritebackConnectorsCount();
  writeback_count = std::min(writeback_count, 1U);
  /* Currently, only 1 virtual display is supported. Other cases need testing */
  ALOGI("Max virtual display count: %d", writeback_count);
  return writeback_count;
}

auto DrmHwc::GetConstDisplay(DisplayHandle display_handle) const
    -> std::optional<ConstDisplay> {
  std::shared_lock lock(displays_mutex_);
  SharedScopedLockAssertion lock_assertion(displays_mutex_);

  if (const auto *display = GetConstDisplayLocked(display_handle))
    return std::make_optional<ConstDisplay>(*display, std::move(lock));
  return std::nullopt;
}

auto DrmHwc::GetMutableDisplay(DisplayHandle display_handle)
    -> std::optional<MutableDisplay> {
  std::unique_lock lock(displays_mutex_);
  UniqueScopedLockAssertion lock_assertion(displays_mutex_);

  if (auto *display = GetMutableDisplayLocked(display_handle))
    return std::make_optional<MutableDisplay>(*display, std::move(lock));
  return std::nullopt;
}

std::vector<DisplayHandle> DrmHwc::GetDisplayHandles() const {
  std::vector<DisplayHandle> display_handles;
  AnnotatedSharedScopedLock lock(displays_mutex_);
  display_handles.reserve(displays_.size());
  for (const auto &[handle, _] : displays_) {
    display_handles.push_back(handle);
  }
  return display_handles;
}

void DrmHwc::DeinitDisplays() {
  std::scoped_lock lock(displays_mutex_);

  boot_animation_display_ = nullptr;
  displays_.clear();
  display_handles_.clear();
  displays_for_removal_list_.clear();
  last_display_handle_ = kPrimaryDisplay;
  needs_hotplug_replay_ = false;
  needs_hdcp_replay_ = false;
  hotplug_event_queue_.RetrieveAndFlush();
}

void DrmHwc::LogRefreshRateChanges() {
  std::vector<int32_t> refresh_rates;
  {
    AnnotatedSharedScopedLock lock(displays_mutex_);

    refresh_rates.reserve(displays_.size());
    for (const auto &[_, display] : displays_) {
      if (const HwcDisplayConfig *config = display->GetCurrentConfig()) {
        refresh_rates.push_back(
            static_cast<int32_t>(lround(config->mode.GetVRefresh())));
      }
    }
  }

  if (refresh_rates_reporter_)
    refresh_rates_reporter_->UpdateRefreshRates(refresh_rates);
}

HwcDisplay::ConfigError DrmHwc::SetActiveConfigs(
    const std::vector<DesiredDisplayConfig> &desired_configs) {
  std::scoped_lock lock(displays_mutex_);

  if (desired_configs.empty()) {
    return HwcDisplay::ConfigError::kBadConfig;
  }

  for (const auto &desired_config : desired_configs) {
    const HwcDisplay *display = GetConstDisplayLocked(
        desired_config.display_id);
    if (display == nullptr) {
      return HwcDisplay::ConfigError::kBadDisplay;
    }
    const HwcDisplayConfig *new_config = display->GetConfig(
        desired_config.config_id);
    if (new_config == nullptr) {
      return HwcDisplay::ConfigError::kBadConfig;
    }
    if (desired_config.seamless &&
        !display->IsSeamlessConfigAllowed(*new_config)) {
      return HwcDisplay::ConfigError::kSeamlessNotAllowed;
    }
  }

  // Queue a config change to the next present if possible for one display.
  // In a future world seamless modeset will come alongside the composition, but
  // for now to avoid janking and "stealing" the non-blocking commit, if we can
  // do a seamless modeset we only queue it.
  if (desired_configs.size() == 1) {
    HwcDisplay *first_display = GetMutableDisplayLocked(
        desired_configs[0].display_id);
    if (!first_display->IsInHeadlessMode()) {
      QueuedConfigTiming unused_timing{};
      HwcDisplay::ConfigError
          error = first_display
                      ->QueueConfig(desired_configs[0].config_id,
                                    ResourceManager::GetTimeMonotonicNs(),
                                    &unused_timing);

      if (error == HwcDisplay::ConfigError::kNone) {
        return HwcDisplay::ConfigError::kNone;
      }
      // Fall back to non-QueueConfig path if seamless wasn't allowed.
      if (error != HwcDisplay::ConfigError::kSeamlessNotAllowed) {
        // The only other failure possible for queue config is bad config.
        return HwcDisplay::ConfigError::kBadConfig;
      }
    }
  }

  std::vector<std::pair<AtomicStateManager *, AtomicCommitArgs>> commit_args;
  std::vector<HwcDisplay *> committed_displays;
  std::vector<std::pair<HwcDisplay *, ConfigId>> staged_only_configs;

  for (const auto &desired_config : desired_configs) {
    HwcDisplay *display = GetMutableDisplayLocked(desired_config.display_id);
    // Headless displays and powered-off / deferred displays must not be added
    // to the KMS modeset commit batch; stage their requested config in memory
    // only after any active displays in the batch commit successfully.
    if (display->IsInHeadlessMode() ||
        display->IsCommitDeferredUntilPowerOn()) {
      staged_only_configs.emplace_back(display, desired_config.config_id);
      continue;
    }

    auto display_args = display->CreateModesetCommit(desired_config.config_id);
    if (!display_args) {
      return HwcDisplay::ConfigError::kBadConfig;
    }
    display_args->seamless = desired_config.seamless;
    display_args->blocking = !desired_config.seamless;
    commit_args.emplace_back(display->GetPipe().atomic_state_manager.get(),
                             *display_args);
    committed_displays.push_back(display);
  }

  if (!commit_args.empty()) {
    auto &atomic_commit_sink = committed_displays.front()
                                   ->GetPipe()
                                   .device->GetAtomicCommitSink();

    auto status_or_result = atomic_commit_sink.ExecuteAtomicCommit(commit_args);
    const auto &result = status_or_result.GetValue();
    if (!status_or_result.IsSuccess() || !result.has_value() ||
        result.value().size() != commit_args.size()) {
      ALOGE("Invalid desired modes");
      return HwcDisplay::ConfigError::kConfigFailed;
    }
    const auto &results = result.value();
    for (size_t i = 0; i < commit_args.size(); i++) {
      if (results[i].first != commit_args[i].first) {
        ALOGE("Commit results don't match request");
        return HwcDisplay::ConfigError::kConfigFailed;
      }
      committed_displays[i]->ApplyCommitChanges(commit_args[i].second);
    }
    QueueLogRefreshRateChanges();
  }

  for (const auto &[display, config_id] : staged_only_configs) {
    display->SetConfig(config_id);
  }
  return HwcDisplay::ConfigError::kNone;
}

void DrmHwc::HotplugEventQueue::Add(DisplayHandle display_handle,
                                    DisplayStatus display_status) {
  std::scoped_lock lock(mutex_);
  if (display_status == DisplayStatus::kDisconnected) {
    // Erase any prior queued kConnected or kLinkTrainingFailed events for this
    // handle so FlushHotplugEvents()'s two-pass (disconnects-first) dispatch
    // cannot invert a (kConnected, kDisconnected) sequence into
    // (kDisconnected, kConnected) and leave a disconnected display active in
    // SurfaceFlinger. Preserve kIncompatibleCable so cable error notifications
    // are still delivered alongside the disconnect.
    events_
        .erase(std::remove_if(events_.begin(), events_.end(),
                              [display_handle](const auto &event) {
                                return event.first == display_handle &&
                                       (event.second ==
                                            DisplayStatus::kConnected ||
                                        event.second ==
                                            DisplayStatus::kLinkTrainingFailed);
                              }),
               events_.end());
  }
  for (auto it = events_.rbegin(); it != events_.rend(); ++it) {
    if (it->first == display_handle) {
      if (it->second == display_status) {
        return;
      }
      break;
    }
  }
  events_.emplace_back(display_handle, display_status);
}

void DrmHwc::HotplugEventQueue::PrependConnected(
    const std::vector<DisplayHandle> &handles) {
  if (handles.empty()) {
    return;
  }
  std::scoped_lock lock(mutex_);
  events_.erase(std::remove_if(events_.begin(), events_.end(),
                               [&handles](const auto &event) {
                                 return event.second ==
                                            DisplayStatus::kConnected &&
                                        std::find(handles.begin(),
                                                  handles.end(),
                                                  event.first) != handles.end();
                               }),
                events_.end());
  Events connected_events;
  connected_events.reserve(handles.size());
  for (DisplayHandle handle : handles) {
    connected_events.emplace_back(handle, DisplayStatus::kConnected);
  }
  events_.insert(events_.begin(), connected_events.begin(),
                 connected_events.end());
}

DrmHwc::HotplugEventQueue::Events DrmHwc::HotplugEventQueue::RetrieveAndFlush() {
  Events events;
  {
    std::scoped_lock lock(mutex_);
    std::swap(events, events_);
  }
  return events;
}

bool DrmHwc::InitEarlyBootAnimation(HwcDisplay *display) {
  if (!Properties::EarlyBootAnimationEnabled() ||
      Properties::EarlyBootAnimationCompleted() ||
      IsEarlyBootAnimationActive()) {
    return false;
  }
  if (display == nullptr || display->GetHandle() != kPrimaryDisplay ||
      display->IsInHeadlessMode() ||
      display->GetPipe().connector->Get()->IsExternal()) {
    return false;
  }
  boot_animation_ = EarlyBootAnimation::CreateInstance(display,
                                                       &resource_manager_);
  boot_animation_display_ = boot_animation_ ? display : nullptr;
  if (!boot_animation_) {
    ALOGW(
        "EarlyBootAnimation: Failed to initialize boot animation on primary "
        "display, skipping");
    Properties::SetEarlyBootAnimationCompleted(true);
    return false;
  }
  return true;
}

void DrmHwc::AbortEarlyBootAnimation() {
  boot_animation_display_ = nullptr;
  if (boot_animation_) {
    boot_animation_.reset();
    Properties::SetEarlyBootAnimationCompleted(true);
  }
}

void DrmHwc::StartEarlyBootAnimation() {
  if (!Properties::EarlyBootAnimationEnabled() ||
      Properties::EarlyBootAnimationCompleted() ||
      IsEarlyBootAnimationActive()) {
    return;
  }
  {
    std::scoped_lock lock(displays_mutex_);
    auto *primary_display = GetMutableDisplayLocked(kPrimaryDisplay);
    if (!boot_animation_ || boot_animation_display_ != primary_display) {
      if (!InitEarlyBootAnimation(primary_display)) {
        ALOGW(
            "EarlyBootAnimation: Failed to initialize boot animation on "
            "primary display, skipping");
        Properties::SetEarlyBootAnimationCompleted(true);
        return;
      }
    }
  }
  // Clear boot_animation_display_ once Start() is invoked so a subsequent
  // InitEarlyBootAnimation() after StopEarlyBootAnimation() creates a fresh
  // instance rather than reusing a stopped one. Track active playback via an
  // atomic flag rather than reading boot_animation_ from UEventListener without
  // GetMainLock().
  boot_animation_display_ = nullptr;
  early_boot_animation_active_.store(true, std::memory_order_release);
  if (!boot_animation_->Start()) {
    StopEarlyBootAnimation();
  }
}

void DrmHwc::WaitForCompletionAndStopEarlyBootAnimation() {
  if (boot_animation_) {
    boot_animation_->WaitForCompletion();
  }
  StopEarlyBootAnimation();
}

void DrmHwc::StopEarlyBootAnimation() {
  boot_animation_display_ = nullptr;
  if (boot_animation_) {
    boot_animation_->Stop();
  }
  if (early_boot_animation_active_.exchange(false, std::memory_order_acq_rel)) {
    resource_manager_.FlushDeferredHotplug();
  }
}

bool DrmHwc::IsEarlyBootAnimationActive() const {
  return early_boot_animation_active_.load(std::memory_order_acquire);
}

}  // namespace android::drm_hwcomposer
