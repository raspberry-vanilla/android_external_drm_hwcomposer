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

#include <drm/drm_mode.h>
#include <fcntl.h>  // IWYU pragma: keep
#include <sys/types.h>
#include <unistd.h>
#include <xf86drmMode.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "backend/Backend.h"
#include "backend/GenericBackend.h"
#include "bufferinfo/BufferInfo.h"
#include "bufferinfo/BufferInfoGetter.h"
#include "drm/AtomicCommitSink.h"
#include "drm/AtomicStateManager.h"
#include "drm/CommitStatus.h"
#include "drm/DrmAtomicStateManager.h"
#include "drm/DrmColorOp.h"
#include "drm/DrmConnector.h"
#include "drm/DrmCrtc.h"
#include "drm/DrmDevice.h"
#include "drm/DrmDisplayPipeline.h"
#include "drm/DrmEncoder.h"
#include "drm/DrmFbImporter.h"
#include "drm/DrmMode.h"
#include "drm/DrmPlane.h"
#include "drm/DrmProperty.h"
#include "drm/DrmUnique.h"
#include "utils/fd.h"

namespace android::drm_hwcomposer {

constexpr uint16_t kFakeDefaultModeWidth = 1920;
constexpr uint16_t kFakeDefaultModeHeight = 1080;
constexpr uint32_t kFakeDefaultModeVRefresh = 60;
constexpr uint16_t kFakeModeHTotal = 2000;
constexpr uint16_t kFakeModeVTotal = 1000;
constexpr uint32_t kFakeModeClockMultiplier = 2000;
constexpr uint32_t kFakeConnectorBaseId = 100;
constexpr uint32_t kFakeConnectorCrtcPropId = 10;
constexpr uint32_t kFakeCrtcActivePropId = 20;
constexpr uint32_t kFakeCrtcModePropId = 21;
constexpr uint32_t kFakeCrtcOutFencePropId = 22;
constexpr uint32_t kFakeCrtcCtmPropId = 23;
constexpr uint32_t kFakeCrtcGammaLutPropId = 24;
constexpr uint32_t kFakeCrtcGammaLutSizePropId = 25;
constexpr uint32_t kFakeCrtcCtmOffsetPropId = 26;
constexpr uint32_t kFakeCrtcDegammaLutPropId = 28;
constexpr uint64_t kFakeGammaLutSize = 256;
constexpr uint32_t kFakePlaneBaseId = 300;
constexpr uint32_t kFakePlaneCrtcPropId = 30;
constexpr uint32_t kFakePlaneFbPropId = 31;
constexpr uint32_t kFakePlaneCrtcXPropId = 32;
constexpr uint32_t kFakePlaneCrtcYPropId = 33;
constexpr uint32_t kFakePlaneCrtcWPropId = 34;
constexpr uint32_t kFakePlaneCrtcHPropId = 35;
constexpr uint32_t kFakePlaneSrcXPropId = 36;
constexpr uint32_t kFakePlaneSrcYPropId = 37;
constexpr uint32_t kFakePlaneSrcWPropId = 38;
constexpr uint32_t kFakePlaneSrcHPropId = 39;
constexpr uint32_t kFakePlaneColorPipelinePropId = 49;
constexpr uint32_t kFakeContentProtectionPropId = 40;
constexpr uint32_t kFakeHdcpContentTypePropId = 41;
constexpr uint32_t kFakeLinkStatusPropId = 42;
inline constexpr uint32_t kFakeDpmsPropId = 43;
constexpr uint32_t kFakeColorOpBaseId = 400;
constexpr uint32_t kFakeColorOpTypePropId = 44;
constexpr uint32_t kFakeColorOpNextPropId = 45;
constexpr uint32_t kFakeColorOpBypassPropId = 46;
constexpr uint32_t kFakeColorOpDataPropId = 47;
inline constexpr uint32_t kFakePathPropId = 48;
constexpr uint32_t kFakeColorspacePropId = 50;
constexpr uint32_t kFakeHdrOutputMetadataPropId = 51;
constexpr uint32_t kFakeWritebackFbIdPropId = 52;
constexpr uint32_t kFakeWritebackOutFencePropId = 53;
constexpr uint32_t kFakeAllCrtcsMask = 0xFFFFFFFFU;
constexpr uint32_t kFakeFbBaseId = 500;
constexpr uint32_t kFakeBlobBaseId = 1000;
constexpr uint32_t kFakeConnectorMmWidth = 500;
constexpr uint32_t kFakeConnectorMmHeight = 300;
constexpr uint32_t kFakeBitsPerByte = 8;

inline void InitFakeDrmProperty(DrmProperty& prop, uint32_t obj_id,
                                uint32_t prop_id, const char* name,
                                uint32_t flags = DRM_MODE_PROP_RANGE,
                                uint64_t value = 0,
                                uint64_t range_max = UINT64_MAX) {
  drmModePropertyRes raw_prop{};
  raw_prop.prop_id = prop_id;
  raw_prop.flags = flags;
  std::strncpy(raw_prop.name, name, DRM_PROP_NAME_LEN - 1);
  uint64_t values[2] = {0, range_max};
  raw_prop.count_values = 2;
  raw_prop.values = values;
  drm_mode_property_enum enums[3] = {{0, "0"}, {1, "1"}, {value, "value"}};
  raw_prop.count_enums = value > 1 ? 3 : 2;
  raw_prop.enums = enums;
  prop.Init(nullptr, obj_id, &raw_prop, value);
}

struct AtomicReqItemView {
  uint32_t object_id;
  uint32_t property_id;
  uint64_t value;
  uint32_t cursor;
};

struct AtomicReqView {
  uint32_t cursor;
  uint32_t size_items;
  AtomicReqItemView* items;
};

inline std::vector<AtomicReqItemView> GetAtomicReqItems(
    drmModeAtomicReqPtr req) {
  if (req == nullptr) {
    return {};
  }
  const int cursor = drmModeAtomicGetCursor(req);
  if (cursor <= 0) {
    return {};
  }
  AtomicReqView view{};
  std::memcpy(&view, req, sizeof(view));
  if (view.items == nullptr) {
    return {};
  }
  std::vector<AtomicReqItemView> items(static_cast<size_t>(cursor));
  std::memcpy(items.data(), view.items,
              items.size() * sizeof(AtomicReqItemView));
  return items;
}

// Inspects the latest value queued for (obj_id, prop_id) inside an uncommitted
// drmModeAtomicReq by mirroring libdrm's internal _drmModeAtomicReq layout.
inline std::optional<uint64_t> GetAtomicReqPropertyValue(
    drmModeAtomicReqPtr req, uint32_t obj_id, uint32_t prop_id) {
  std::optional<uint64_t> result;
  for (const auto& item : GetAtomicReqItems(req)) {
    if (item.object_id == obj_id && item.property_id == prop_id) {
      result = item.value;
    }
  }
  return result;
}

inline DrmMode CreateFakeDrmMode(uint16_t width = kFakeDefaultModeWidth,
                                 uint16_t height = kFakeDefaultModeHeight,
                                 uint32_t vrefresh = kFakeDefaultModeVRefresh,
                                 uint32_t type = DRM_MODE_TYPE_PREFERRED,
                                 const char* name = "1920x1080") {
  drmModeModeInfo mode_info{};
  mode_info.hdisplay = width;
  mode_info.vdisplay = height;
  mode_info.htotal = kFakeModeHTotal;
  mode_info.vtotal = kFakeModeVTotal;
  mode_info.vrefresh = vrefresh;
  mode_info.clock = vrefresh * kFakeModeClockMultiplier;
  mode_info.type = type;
  std::strncpy(mode_info.name, name, DRM_DISPLAY_MODE_LEN - 1);
  return DrmMode(&mode_info);
}

class FakeAtomicCommitSink : public AtomicCommitSink {
 public:
  CommitStatus TestAtomicCommit(
      const std::vector<std::pair<AtomicStateManager*, AtomicCommitArgs>>& args)
      const override {
    ++test_commit_count_;
    last_test_args_.clear();
    for (const auto& [manager, commit_args] : args) {
      AtomicCommitArgs mutable_args = commit_args;
      if (drive_state_manager_ && manager != nullptr) {
        auto req = manager->GetAtomicModeReqForArgs(mutable_args);
        if (mutable_args.HasInputs() && !req) {
          return CommitStatus::Failure(-EINVAL);
        }
      }
      last_test_args_.push_back(mutable_args);
    }
    if (test_commit_hook_) {
      return test_commit_hook_(args);
    }
    return next_test_status_;
  }

  CommitStatusOr<
      std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>>>
  ExecuteAtomicCommit(
      const std::vector<std::pair<AtomicStateManager*, AtomicCommitArgs>>& args)
      const override {
    ++execute_commit_count_;
    commit_history_.emplace_back();
    for (const auto& [manager, commit_args] : args) {
      commit_history_.back().push_back(commit_args);
    }

    if (execute_commit_hook_) {
      return execute_commit_hook_(args);
    }

    if (!next_execute_status_.success) {
      return CommitStatusOr<
          std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>>>(
          next_execute_status_);
    }

    std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>> results;
    effective_commit_history_.emplace_back();
    for (const auto& [manager, commit_args] : args) {
      AtomicCommitArgs mutable_args = commit_args;
      if (drive_state_manager_ && manager != nullptr) {
        auto req = manager->GetAtomicModeReqForArgs(mutable_args);
        effective_commit_history_.back().push_back(mutable_args);
        if (!mutable_args.HasInputs()) {
          results.emplace_back(manager, AtomicCommitResult{});
          continue;
        }
        if (!req) {
          return CommitStatusOr<
              std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>>>(
              CommitStatus::Failure(-EINVAL));
        }
        manager->WaitLastFrame();
        auto result = manager->FinishPendingRequest(mutable_args,
                                                    std::move(req));
        results.emplace_back(manager, std::move(result));
      } else {
        effective_commit_history_.back().push_back(mutable_args);
        results.emplace_back(manager, AtomicCommitResult{});
      }
    }
    return CommitStatusOr<
        std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>>>(
        results);
  }

  void SetDriveStateManager(bool drive) {
    drive_state_manager_ = drive;
  }

  void SetNextTestStatus(CommitStatus status) {
    next_test_status_ = status;
  }

  void SetNextExecuteStatus(CommitStatus status) {
    next_execute_status_ = status;
  }

  void SetTestCommitHook(
      std::function<CommitStatus(
          const std::vector<std::pair<AtomicStateManager*, AtomicCommitArgs>>&)>
          hook) {
    test_commit_hook_ = std::move(hook);
  }

  void SetExecuteCommitHook(
      std::function<CommitStatusOr<
          std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>>>(
          const std::vector<std::pair<AtomicStateManager*, AtomicCommitArgs>>&)>
          hook) {
    execute_commit_hook_ = std::move(hook);
  }

  size_t GetTestCommitCount() const {
    return test_commit_count_;
  }

  size_t GetExecuteCommitCount() const {
    return execute_commit_count_;
  }

  const std::vector<std::vector<AtomicCommitArgs>>& GetCommitHistory() const {
    return commit_history_;
  }

  const std::vector<std::vector<AtomicCommitArgs>>& GetEffectiveCommitHistory()
      const {
    return effective_commit_history_;
  }

  void ClearHistory() {
    test_commit_count_ = 0;
    execute_commit_count_ = 0;
    last_test_args_.clear();
    commit_history_.clear();
    effective_commit_history_.clear();
  }

 private:
  bool drive_state_manager_ = false;
  mutable size_t test_commit_count_ = 0;
  mutable size_t execute_commit_count_ = 0;
  mutable std::vector<AtomicCommitArgs> last_test_args_;
  mutable std::vector<std::vector<AtomicCommitArgs>> commit_history_;
  mutable std::vector<std::vector<AtomicCommitArgs>> effective_commit_history_;
  CommitStatus next_test_status_ = CommitStatus::Success();
  CommitStatus next_execute_status_ = CommitStatus::Success();
  std::function<CommitStatus(
      const std::vector<std::pair<AtomicStateManager*, AtomicCommitArgs>>&)>
      test_commit_hook_;
  std::function<CommitStatusOr<
      std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>>>(
      const std::vector<std::pair<AtomicStateManager*, AtomicCommitArgs>>&)>
      execute_commit_hook_;
};

class NoOpBindable : public PipelineBindable<NoOpBindable> {};

class FakeDrmConnector : public DrmConnector {
 public:
  using PropHook = std::function<void(uint32_t, const std::string&, uint32_t,
                                      uint32_t, uint64_t)>;

  FakeDrmConnector(DrmDevice* dev, uint32_t encoder_id,
                   bool is_external = false, uint32_t width = 0,
                   uint32_t height = 0,
                   uint32_t connector_id = kFakeConnectorBaseId,
                   uint32_t index = 0, PropHook prop_hook = nullptr,
                   bool is_writeback = false)
      : DrmConnector(nullptr, dev, index),
        connector_id_(connector_id),
        encoder_id_(encoder_id),
        is_external_(is_external),
        is_writeback_(is_writeback),
        width_(width),
        height_(height),
        prop_hook_(std::move(prop_hook)) {
    InitFakeDrmProperty(crtc_id_property_, connector_id_,
                        kFakeConnectorCrtcPropId, "CRTC_ID",
                        DRM_MODE_PROP_OBJECT, 0);
    if (is_writeback_) {
      InitFakeDrmProperty(writeback_fb_id_property_, connector_id_,
                          kFakeWritebackFbIdPropId, "WRITEBACK_FB_ID",
                          DRM_MODE_PROP_OBJECT, 0);
      InitFakeDrmProperty(writeback_out_fence_property_, connector_id_,
                          kFakeWritebackOutFencePropId,
                          "WRITEBACK_OUT_FENCE_PTR", DRM_MODE_PROP_RANGE, 0);
    }
  }

  void SetPropHook(PropHook hook) {
    prop_hook_ = std::move(hook);
  }

  static DrmModeConnectorUnique MakeFakeRawConnector(
      uint32_t connector_id, uint32_t encoder_id, uint32_t connector_type,
      uint32_t connector_type_id = 1,
      const std::vector<drmModeModeInfo>& raw_modes = {}) {
    auto* raw = new drmModeConnector{};
    raw->connector_id = connector_id;
    raw->encoder_id = encoder_id;
    raw->connector_type = connector_type;
    raw->connector_type_id = connector_type_id;
    raw->connection = DRM_MODE_CONNECTED;
    if (!raw_modes.empty()) {
      raw->count_modes = static_cast<int>(raw_modes.size());
      raw->modes = new drmModeModeInfo[raw_modes.size()];
      std::memcpy(raw->modes, raw_modes.data(),
                  raw_modes.size() * sizeof(drmModeModeInfo));
    }
    return {raw, [](drmModeConnector* it) {
              delete[] it->modes;
              delete it;
            }};
  }

  void InitRawConnector(uint32_t connector_type,
                        uint32_t connector_type_id = 1) {
    connector_type_id_ = connector_type_id;
    connector_ = MakeFakeRawConnector(connector_id_, encoder_id_,
                                      connector_type, connector_type_id);
    connector_->connection = connected_ ? DRM_MODE_CONNECTED
                                        : DRM_MODE_DISCONNECTED;
  }

  bool CallBaseInit() {
    if (!connector_) {
      InitRawConnector(is_external_ ? DRM_MODE_CONNECTOR_DisplayPort
                                    : DRM_MODE_CONNECTOR_eDP);
    }
    return DrmConnector::Init();
  }

  int CallBaseUpdateModesAndProperties() {
    if (!connector_) {
      InitRawConnector(is_external_ ? DRM_MODE_CONNECTOR_DisplayPort
                                    : DRM_MODE_CONNECTOR_eDP);
    }
    return DrmConnector::UpdateModesAndProperties();
  }

  void SetEdidBlobData(std::vector<uint8_t> edid_bytes) {
    edid_bytes_ = std::move(edid_bytes);
  }

  DrmModePropertyBlobUnique GetEdidBlob() override {
    if (edid_bytes_.empty()) {
      return DrmConnector::GetEdidBlob();
    }
    auto* blob = new drmModePropertyBlobRes{};
    auto* data = new uint8_t[edid_bytes_.size()];
    std::memcpy(data, edid_bytes_.data(), edid_bytes_.size());
    blob->id = 1;
    blob->length = static_cast<uint32_t>(edid_bytes_.size());
    blob->data = data;
    return {blob, [](drmModePropertyBlobRes* it) {
              delete[] static_cast<uint8_t*>(it->data);
              delete it;
            }};
  }

  void SetLinkStatusPropertyValue(uint64_t value);

  uint32_t GetId() const override {
    return connector_id_;
  }

  uint32_t GetCurrentEncoderId() const override {
    return encoder_id_;
  }

  bool SupportsEncoder(DrmEncoder& enc) const override {
    if (is_writeback_) {
      return enc.GetId() == encoder_id_;
    }
    return DrmConnector::SupportsEncoder(enc);
  }

  bool IsExternal() const override {
    if (is_writeback_) {
      return false;
    }
    return connector_ ? DrmConnector::IsExternal() : is_external_;
  }

  bool IsInternal() const override {
    if (is_writeback_) {
      return false;
    }
    return connector_ ? DrmConnector::IsInternal() : !is_external_;
  }

  bool IsWriteback() const override {
    return connector_ ? DrmConnector::IsWriteback() : is_writeback_;
  }

  bool IsConnected() const override {
    return connector_ ? DrmConnector::IsConnected() : connected_;
  }

  void SetConnected(bool connected) {
    connected_ = connected;
    if (connector_) {
      connector_->connection = connected ? DRM_MODE_CONNECTED
                                         : DRM_MODE_DISCONNECTED;
    }
  }

  void SetPendingConnected(bool connected) {
    pending_connected_ = connected;
  }

  std::string GetName() const override {
    return name_;
  }

  void SetName(std::string name) {
    name_ = std::move(name);
  }

  int UpdateModesAndProperties() override {
    IncrementProbeGeneration();
    return UpdateModesAndPropertiesImpl();
  }

  ProbedState ProbeModesAndPropertiesOffLock() override {
    ProbedState state{};
    state.handled_by_override = true;
    state.status = UpdateModesAndPropertiesImpl();
    return state;
  }

 private:
  int UpdateModesAndPropertiesImpl() {
    ++update_modes_call_count_;
    if (pending_connected_.has_value()) {
      SetConnected(*pending_connected_);
      pending_connected_.reset();
    }
    if (update_modes_hook_) {
      update_modes_hook_();
    }
    if (!IsConnected() || !modes_.empty()) {
      SetReportedIncompatibleCable(false);
    }
    return update_modes_result_;
  }

 public:
  void SetUpdateModesResult(int res) {
    update_modes_result_ = res;
  }

  void SetUpdateModesHook(std::function<void()> hook) {
    update_modes_hook_ = std::move(hook);
  }

  size_t GetUpdateModesCallCount() const {
    return update_modes_call_count_;
  }

  void ResetUpdateModesCallCount() {
    update_modes_call_count_ = 0;
  }

  uint32_t GetConnectorType() const override {
    if (connector_) {
      return connector_->connector_type;
    }
    if (is_writeback_) {
      return DRM_MODE_CONNECTOR_WRITEBACK;
    }
    return is_external_ ? DRM_MODE_CONNECTOR_DisplayPort
                        : DRM_MODE_CONNECTOR_eDP;
  }

  uint32_t GetConnectorTypeId() const override {
    if (connector_) {
      return connector_->connector_type_id;
    }
    return connector_type_id_;
  }

  uint32_t GetMmWidth() const override {
    return width_;
  }

  void SetMstPath(std::string path) {
    mst_path_ = std::move(path);
    InitFakeDrmProperty(path_property_, connector_id_, kFakePathPropId, "PATH",
                        DRM_MODE_PROP_BLOB, mst_path_.empty() ? 0 : 1);
    UpdateCachedMstPath();
  }

  uint32_t GetMmHeight() const override {
    return height_;
  }

  void SetMmSize(uint32_t width, uint32_t height) {
    width_ = width;
    height_ = height;
  }

  bool QueryContentProtectionEnabled() override {
    return content_protection_property_.GetId() != 0 &&
           content_protection_enabled_simulated_;
  }

  void SetContentProtectionEnabled(bool enabled) {
    content_protection_enabled_simulated_ = enabled;
  }

  void SetContentProtectionPropertySupported(bool supported) {
    if (supported) {
      SetContentProtectionPropertyValue(0);
    }
  }

  void SetContentProtectionPropertyValue(uint64_t value) {
    InitFakeDrmProperty(content_protection_property_, connector_id_,
                        kFakeContentProtectionPropId, "Content Protection",
                        DRM_MODE_PROP_ENUM, value);
    if (prop_hook_) {
      prop_hook_(connector_id_, "Content Protection",
                 kFakeContentProtectionPropId, DRM_MODE_PROP_ENUM, value);
    }
  }

  void SetHdcpContentTypePropertySupported(bool supported) {
    if (supported) {
      InitFakeDrmProperty(hdcp_content_type_property_, connector_id_,
                          kFakeHdcpContentTypePropId, "HDCP Content Type",
                          DRM_MODE_PROP_ENUM, 0);
    }
  }

  // Mirrors the kernel's Colorspace enum (DRM_MODE_COLORIMETRY_*) and fills
  // the connector's enum map, as DrmConnector::Init() does on hardware.
  void SetColorspacePropertySupported(bool supported, uint64_t value = 0) {
    if (supported) {
      constexpr uint64_t kBt2020RgbVal = 9;
      uint64_t values[] = {0, kBt2020RgbVal};
      drm_mode_property_enum enums[] = {{0, "Default"},
                                        {kBt2020RgbVal, "BT2020_RGB"}};
      drmModePropertyRes raw_prop{};
      raw_prop.prop_id = kFakeColorspacePropId;
      raw_prop.flags = DRM_MODE_PROP_ENUM;
      std::strncpy(raw_prop.name, "Colorspace", DRM_PROP_NAME_LEN - 1);
      raw_prop.count_values = 2;
      raw_prop.values = values;
      raw_prop.count_enums = 2;
      raw_prop.enums = enums;
      colorspace_property_.Init(nullptr, connector_id_, &raw_prop, value);
      PopulateColorspaceEnumMap(colorspace_property_, colorspace_enum_map_);
    }
  }

  void SetHdrOutputMetadataPropertySupported(bool supported) {
    if (supported) {
      InitFakeDrmProperty(hdr_output_metadata_property_, connector_id_,
                          kFakeHdrOutputMetadataPropId, "HDR_OUTPUT_METADATA",
                          DRM_MODE_PROP_BLOB, 0);
    }
  }

  void SetModes(std::vector<DrmMode> modes) {
    modes_ = std::move(modes);
  }

  void SetCrtcIdPropertyValue(uint64_t value);

 protected:
  bool GetPathPropertyBlobData(std::vector<char>& path_data) const override {
    if (IsDeleted()) {
      return false;
    }
    if (!mst_path_.empty()) {
      path_data.assign(mst_path_.begin(), mst_path_.end());
      return true;
    }
    return DrmConnector::GetPathPropertyBlobData(path_data);
  }

 private:
  const uint32_t connector_id_;
  const uint32_t encoder_id_;
  const bool is_external_;
  const bool is_writeback_;
  uint32_t width_;
  uint32_t height_;
  uint32_t connector_type_id_ = 1;
  PropHook prop_hook_;
  bool connected_ = true;
  std::optional<bool> pending_connected_;
  int update_modes_result_ = 0;
  size_t update_modes_call_count_ = 0;
  std::function<void()> update_modes_hook_;
  std::string name_ = "FakeConnector-1";
  bool content_protection_enabled_simulated_ = false;
  std::vector<uint8_t> edid_bytes_;
  std::string mst_path_;
};

class FakeDrmEncoder : public DrmEncoder {
 public:
  FakeDrmEncoder(uint32_t id, uint32_t crtc_id)
      : DrmEncoder(MakeFakeRawEncoder(id, crtc_id, kFakeAllCrtcsMask), 0),
        id_(id),
        crtc_id_(crtc_id) {
  }

  FakeDrmEncoder(DrmModeEncoderUnique enc, uint32_t index)
      : DrmEncoder(std::move(enc), index),
        id_(enc_ ? enc_->encoder_id : 0),
        crtc_id_(enc_ ? enc_->crtc_id : 0) {
  }

  static DrmModeEncoderUnique MakeFakeRawEncoder(
      uint32_t id, uint32_t crtc_id, uint32_t possible_crtcs_mask,
      uint32_t possible_clones_mask = kFakeAllCrtcsMask) {
    auto* raw = new drmModeEncoder{};
    raw->encoder_id = id;
    raw->crtc_id = crtc_id;
    raw->possible_crtcs = possible_crtcs_mask;
    raw->possible_clones = possible_clones_mask;
    return {raw, [](drmModeEncoder* it) { delete it; }};
  }

  void InitRawEncoder(uint32_t possible_crtcs_mask,
                      uint32_t possible_clones_mask = kFakeAllCrtcsMask) {
    enc_ = MakeFakeRawEncoder(id_, crtc_id_, possible_crtcs_mask,
                              possible_clones_mask);
  }

  uint32_t GetId() const override {
    return id_;
  }

  uint32_t GetCurrentCrtcId() const override {
    return crtc_id_;
  }

  bool SupportsCrtc(DrmCrtc& crtc) override {
    if (supports_crtc_override_) {
      return crtc.GetId() == crtc_id_;
    }
    return DrmEncoder::SupportsCrtc(crtc);
  }

  void SetSupportsCrtcOverride(bool enable) {
    supports_crtc_override_ = enable;
  }

 private:
  const uint32_t id_;
  const uint32_t crtc_id_;
  bool supports_crtc_override_ = false;
};

class FakeDrmCrtc : public DrmCrtc {
 public:
  explicit FakeDrmCrtc(uint32_t id, uint32_t index = 0)
      : DrmCrtc(nullptr, index), id_(id) {
    InitFakeDrmProperty(active_property_, id_, kFakeCrtcActivePropId, "ACTIVE",
                        DRM_MODE_PROP_RANGE, 0);
    InitFakeDrmProperty(mode_property_, id_, kFakeCrtcModePropId, "MODE_ID",
                        DRM_MODE_PROP_BLOB, 0);
    InitFakeDrmProperty(out_fence_ptr_property_, id_, kFakeCrtcOutFencePropId,
                        "OUT_FENCE_PTR", DRM_MODE_PROP_RANGE, 0);
  }

  uint32_t GetId() const override {
    return id_;
  }

  void SetCtmPropertySupported(bool supported) {
    if (supported) {
      InitFakeDrmProperty(ctm_property_, id_, kFakeCrtcCtmPropId, "CTM",
                          DRM_MODE_PROP_BLOB, 0);
    } else {
      ctm_property_ = DrmProperty{};
    }
  }

  void SetCtmOffsetPropertySupported(bool supported) {
    if (supported) {
      InitFakeDrmProperty(ctm_offset_property_, id_, kFakeCrtcCtmOffsetPropId,
                          "CTM_OFFSET", DRM_MODE_PROP_BLOB, 0);
    } else {
      ctm_offset_property_ = DrmProperty{};
    }
  }

  void SetGammaLutPropertiesSupported(bool supported,
                                      uint64_t lut_size = kFakeGammaLutSize) {
    if (supported) {
      InitFakeDrmProperty(gamma_lut_property_, id_, kFakeCrtcGammaLutPropId,
                          "GAMMA_LUT", DRM_MODE_PROP_BLOB, 0);
      InitFakeDrmProperty(gamma_lut_size_property_, id_,
                          kFakeCrtcGammaLutSizePropId, "GAMMA_LUT_SIZE",
                          DRM_MODE_PROP_IMMUTABLE, lut_size);
    }
  }

  void SetGammaLutProperties(uint64_t lut_size, uint64_t initial_blob_id = 0) {
    InitFakeDrmProperty(gamma_lut_property_, id_, kFakeCrtcGammaLutPropId,
                        "GAMMA_LUT", DRM_MODE_PROP_BLOB, initial_blob_id);
    InitFakeDrmProperty(gamma_lut_size_property_, id_,
                        kFakeCrtcGammaLutSizePropId, "GAMMA_LUT_SIZE",
                        DRM_MODE_PROP_RANGE, lut_size);
  }

  void SetDegammaLutProperty(uint64_t initial_blob_id = 0) {
    InitFakeDrmProperty(degamma_lut_property_, id_, kFakeCrtcDegammaLutPropId,
                        "DEGAMMA_LUT", DRM_MODE_PROP_BLOB, initial_blob_id);
  }

  void SetCtmProperty(uint64_t initial_blob_id = 0) {
    InitFakeDrmProperty(ctm_property_, id_, kFakeCrtcCtmPropId, "CTM",
                        DRM_MODE_PROP_BLOB, initial_blob_id);
  }

 private:
  const uint32_t id_;
};

class FakeDrmColorOp : public DrmColorOp {
 public:
  explicit FakeDrmColorOp(uint64_t id = kFakeColorOpBaseId, uint32_t index = 0,
                          uint64_t initial_data_blob = 0)
      : DrmColorOp(nullptr, id, index) {
    InitFakeDrmProperty(type_, static_cast<uint32_t>(id),
                        kFakeColorOpTypePropId, "TYPE", DRM_MODE_PROP_ENUM, 0);
    InitFakeDrmProperty(next_, static_cast<uint32_t>(id),
                        kFakeColorOpNextPropId, "NEXT", DRM_MODE_PROP_OBJECT,
                        0);
    // Match kernel drm_property_create_bool() range [0, 1] so SetBypassValue
    // stages 0 (active) and 1 (bypassed) via RangeMin()/RangeMax().
    InitFakeDrmProperty(bypass_, static_cast<uint32_t>(id),
                        kFakeColorOpBypassPropId, "BYPASS", DRM_MODE_PROP_RANGE,
                        /*value=*/0, /*range_max=*/1);
    InitFakeDrmProperty(data_, static_cast<uint32_t>(id),
                        kFakeColorOpDataPropId, "DATA", DRM_MODE_PROP_BLOB,
                        initial_data_blob);
  }
};

class FakeDrmPlane : public DrmPlane {
 public:
  FakeDrmPlane(DrmDevice& dev, uint32_t type, bool is_valid = true,
               uint32_t plane_id = kFakePlaneBaseId,
               uint32_t possible_crtcs_mask = kFakeAllCrtcsMask)
      : DrmPlane(dev, MakeFakeRawPlane(plane_id, possible_crtcs_mask)),
        is_valid_(is_valid),
        plane_id_(plane_id) {
    type_ = type;
    InitFakeDrmProperty(crtc_property_, plane_id_, kFakePlaneCrtcPropId,
                        "CRTC_ID", DRM_MODE_PROP_OBJECT, 0);
    InitFakeDrmProperty(fb_property_, plane_id_, kFakePlaneFbPropId, "FB_ID",
                        DRM_MODE_PROP_OBJECT, 0);
    InitFakeDrmProperty(crtc_x_property_, plane_id_, kFakePlaneCrtcXPropId,
                        "CRTC_X");
    InitFakeDrmProperty(crtc_y_property_, plane_id_, kFakePlaneCrtcYPropId,
                        "CRTC_Y");
    InitFakeDrmProperty(crtc_w_property_, plane_id_, kFakePlaneCrtcWPropId,
                        "CRTC_W");
    InitFakeDrmProperty(crtc_h_property_, plane_id_, kFakePlaneCrtcHPropId,
                        "CRTC_H");
    InitFakeDrmProperty(src_x_property_, plane_id_, kFakePlaneSrcXPropId,
                        "SRC_X");
    InitFakeDrmProperty(src_y_property_, plane_id_, kFakePlaneSrcYPropId,
                        "SRC_Y");
    InitFakeDrmProperty(src_w_property_, plane_id_, kFakePlaneSrcWPropId,
                        "SRC_W");
    InitFakeDrmProperty(src_h_property_, plane_id_, kFakePlaneSrcHPropId,
                        "SRC_H");
  }

  static DrmModePlaneUnique MakeFakeRawPlane(uint32_t plane_id,
                                             uint32_t possible_crtcs_mask) {
    auto* raw = new drmModePlane{};
    raw->plane_id = plane_id;
    raw->possible_crtcs = possible_crtcs_mask;
    return {raw, [](drmModePlane* it) { delete it; }};
  }

  uint32_t GetId() const override {
    return plane_id_;
  }

  bool IsValidForLayer(const LayerData* /*layer*/) override {
    return is_valid_;
  }

  void SetCrtcIdPropertyValue(uint64_t value) {
    InitFakeDrmProperty(crtc_property_, plane_id_, kFakePlaneCrtcPropId,
                        "CRTC_ID", DRM_MODE_PROP_OBJECT, value);
  }

  void SetFbIdPropertyValue(uint64_t value) {
    InitFakeDrmProperty(fb_property_, plane_id_, kFakePlaneFbPropId, "FB_ID",
                        DRM_MODE_PROP_OBJECT, value);
  }

  void SetHasColorPipeline(bool has_color_pipeline) {
    color_pipeline_.color_ops.clear();
    color_op_type_enum_map_.clear();
    if (has_color_pipeline) {
      AddColorOp(kFakeColorOpBaseId);
      color_op_type_enum_map_[0] = ColorOpType::kMatrix3x4;
    }
  }

  void AddColorOp(uint64_t color_op_id, uint64_t initial_data_blob = 0) {
    color_pipeline_.color_ops.push_back(
        std::make_unique<FakeDrmColorOp>(color_op_id,
                                         static_cast<uint32_t>(
                                             color_pipeline_.color_ops.size()),
                                         initial_data_blob));
  }

  void SetColorPipelinePropertySupported(bool supported,
                                         uint64_t initial_value = 0) {
    if (supported) {
      InitFakeDrmProperty(color_pipeline_property_, plane_id_,
                          kFakePlaneColorPipelinePropId, "COLOR_PIPELINE",
                          DRM_MODE_PROP_ENUM, initial_value);
    } else {
      color_pipeline_property_ = DrmProperty{};
    }
  }

 private:
  const bool is_valid_;
  const uint32_t plane_id_;
};

class FakeFbIdHandle : public DrmFbIdHandle {
 public:
  explicit FakeFbIdHandle(uint32_t fb_id) : DrmFbIdHandle(fb_id) {
  }
};

class FakeDrmFbImporter : public DrmFbImporter {
 public:
  std::shared_ptr<DrmFbIdHandle> GetOrCreateFbId(BufferInfo* /*bo*/) override {
    ++import_count_;
    if (!allow_import_) {
      return nullptr;
    }
    return std::make_shared<FakeFbIdHandle>(++next_fb_id_);
  }

  void SetAllowImport(bool allow) {
    allow_import_ = allow;
  }

  size_t GetImportCount() const {
    return import_count_;
  }

 private:
  bool allow_import_ = true;
  uint32_t next_fb_id_ = kFakeFbBaseId;
  size_t import_count_ = 0;
};

class FakeDrmDevice : public DrmDevice {
 public:
  using ConnectorConfigCallback = std::function<void(FakeDrmConnector&)>;

  explicit FakeDrmDevice(ResourceManager* res_man = nullptr, uint32_t index = 0)
      : DrmDevice(res_man, index) {
    // Provide a valid open file descriptor so libdrm entry points (such as
    // drmModeAtomicCommit) do not fail with -EBADF before reaching the ioctl
    // path.
    int zero_fd = 0;
    const SharedFd non_owning_stdin(&zero_fd, [](const int*) {});
    fd_ = MakeSharedFd(DupFd(non_owning_stdin));
    backend_ = std::make_unique<GenericBackend>(*this);
    auto sink = std::make_unique<FakeAtomicCommitSink>();
    fake_sink_ = sink.get();
    atomic_commit_sink_ = std::move(sink);
    auto importer = std::make_unique<FakeDrmFbImporter>();
    fake_importer_ = importer.get();
    drm_fb_importer_ = std::move(importer);
  }

  DrmModeUserPropertyBlobUnique RegisterUserPropertyBlob(
      const void* /*data*/, size_t /*length*/) const override {
    if (!allow_blob_creation_) {
      return {};
    }
    blob_ids_.push_back(++next_blob_id_);
    return {&blob_ids_.back(), [](uint32_t* /*it*/) {}};
  }

  class FakeDumbBufferFd : public PrimeFdsSharedBase {
   public:
    SharedFd fd;
  };

  std::optional<BufferInfo> CreateDumbBuffer(
      uint32_t width, uint32_t height, uint32_t format,
      uint32_t /*prime_fd_flags*/) override {
    if (!allow_dumb_buffer_) {
      return std::nullopt;
    }
    const uint32_t bytes_per_pixel = BufferInfoGetter::DrmFormatToBpp(format) /
                                     kFakeBitsPerByte;
    BufferInfo bo{};
    bo.width = width;
    bo.height = height;
    bo.format = format;
    bo.pitches[0] = width * bytes_per_pixel;
    bo.sizes[0] = bo.pitches[0] * height;
    int raw_fd = -1;
    if (std::FILE* tmp = std::tmpfile(); tmp != nullptr) {
      // NOLINTNEXTLINE(misc-include-cleaner)
      raw_fd = fcntl(fileno(tmp), F_DUPFD_CLOEXEC, 0);
      std::fclose(tmp);
    }
    if (raw_fd >= 0 &&
        ftruncate(raw_fd, static_cast<off_t>(bo.sizes[0])) == 0) {
      if (dumb_buffer_fill_byte_ != 0) {
        std::vector<uint8_t> init_bytes(bo.sizes[0], dumb_buffer_fill_byte_);
        if (pwrite(raw_fd, init_bytes.data(), init_bytes.size(), 0) !=
            static_cast<ssize_t>(init_bytes.size())) {
          close(raw_fd);
          bo.prime_fds[0] = 1;
          return bo;
        }
      }
      auto holder = std::make_shared<FakeDumbBufferFd>();
      holder->fd = MakeSharedFd(raw_fd);
      bo.prime_fds[0] = raw_fd;
      bo.fds_shared = std::move(holder);
    } else {
      if (raw_fd >= 0) {
        close(raw_fd);
      }
      bo.prime_fds[0] = 1;
    }
    return bo;
  }

  void SetAllowBlobCreation(bool allow) {
    allow_blob_creation_ = allow;
  }

  void SetAllowDumbBuffer(bool allow) {
    allow_dumb_buffer_ = allow;
  }

  void SetDumbBufferFillByte(uint8_t fill_byte) {
    dumb_buffer_fill_byte_ = fill_byte;
  }

  FakeAtomicCommitSink* GetFakeAtomicCommitSink() const {
    return fake_sink_;
  }

  FakeDrmFbImporter* GetFakeFbImporter() const {
    return fake_importer_;
  }

  void SetDefaultFbImporter(std::unique_ptr<DrmFbImporter> importer) {
    drm_fb_importer_ = std::move(importer);
  }

  void SetBackend(std::unique_ptr<Backend> backend) {
    backend_ = std::move(backend);
  }

  struct FakePropertyDef {
    uint32_t prop_id;
    uint32_t flags;
    uint64_t value;
  };

  void RegisterFakeObjectProperty(uint32_t obj_id, const std::string& prop_name,
                                  uint32_t prop_id,
                                  uint32_t flags = DRM_MODE_PROP_RANGE,
                                  uint64_t value = 0) {
    fake_properties_[{obj_id, prop_name}] = FakePropertyDef{
        .prop_id = prop_id,
        .flags = flags,
        .value = value,
    };
  }

  int GetProperty(uint32_t obj_id, uint32_t obj_type, const char* prop_name,
                  DrmProperty* property) const override {
    auto it = fake_properties_.find({obj_id, std::string(prop_name)});
    if (it != fake_properties_.end()) {
      InitFakeDrmProperty(*property, obj_id, it->second.prop_id, prop_name,
                          it->second.flags, it->second.value);
      return 0;
    }
    return DrmDevice::GetProperty(obj_id, obj_type, prop_name, property);
  }

  DrmModeConnectorUnique GetConnector(uint32_t connector_id) const override {
    std::optional<int> injected_err;
    if (auto err_it = get_connector_failure_errno_.find(connector_id);
        err_it != get_connector_failure_errno_.end()) {
      injected_err = err_it->second;
    }
    if (get_connector_hook_) {
      get_connector_hook_(connector_id);
    }
    if (injected_err.has_value()) {
      errno = *injected_err;
      return {};
    }
    auto raw_it = fake_raw_connectors_.find(connector_id);
    if (raw_it != fake_raw_connectors_.end()) {
      return FakeDrmConnector::MakeFakeRawConnector(connector_id,
                                                    raw_it->second.encoder_id,
                                                    raw_it->second
                                                        .connector_type,
                                                    /*connector_type_id=*/1,
                                                    raw_it->second.modes);
    }
    return DrmDevice::GetConnector(connector_id);
  }

  void SetGetConnectorFailureErrno(uint32_t connector_id,
                                   std::optional<int> err) {
    if (err.has_value()) {
      get_connector_failure_errno_[connector_id] = *err;
    } else {
      get_connector_failure_errno_.erase(connector_id);
    }
  }

  struct FakeRawConnectorSpec {
    uint32_t encoder_id = 0;
    uint32_t connector_type = DRM_MODE_CONNECTOR_DisplayPort;
    std::vector<drmModeModeInfo> modes;
  };

  void SetFakeRawConnectorForGetConnector(
      uint32_t connector_id, uint32_t encoder_id, uint32_t connector_type,
      std::vector<drmModeModeInfo> modes = {}) {
    fake_raw_connectors_[connector_id] = FakeRawConnectorSpec{
        .encoder_id = encoder_id,
        .connector_type = connector_type,
        .modes = std::move(modes),
    };
  }

  void SetGetObjectPropertiesFailureErrno(uint32_t obj_id,
                                          std::optional<int> err) {
    if (err.has_value()) {
      get_object_properties_failure_errno_[obj_id] = *err;
    } else {
      get_object_properties_failure_errno_.erase(obj_id);
    }
  }

  void SetGetConnectorHook(std::function<void(uint32_t)> hook) {
    get_connector_hook_ = std::move(hook);
  }

  void SetResourceConnectorIds(std::vector<uint32_t> connector_ids) {
    resource_connector_ids_ = std::move(connector_ids);
  }

  void SetConnectorConfigCallback(ConnectorConfigCallback callback) {
    connector_config_callback_ = std::move(callback);
  }

  void SetGetResourcesHook(std::function<void()> hook) {
    get_resources_hook_ = std::move(hook);
  }

  void SetResetCommitHook(std::function<void()> hook) {
    reset_commit_hook_ = std::move(hook);
  }

  std::optional<uint64_t> GetLastResetReqPropertyValue(uint32_t obj_id,
                                                       uint32_t prop_id) const {
    auto it = last_reset_req_values_.find({obj_id, prop_id});
    if (it != last_reset_req_values_.end()) {
      return it->second;
    }
    return std::nullopt;
  }

  void AddConnector(std::unique_ptr<DrmConnector> connector) {
    connectors_.emplace_back(std::move(connector));
  }

  void AddWritebackConnector(std::unique_ptr<DrmConnector> connector) {
    writeback_connectors_.emplace_back(std::move(connector));
  }

  void AddIgnoredConnector(std::unique_ptr<DrmConnector> connector) {
    ignored_connectors_.emplace_back(std::move(connector));
  }

  void AddWritebackConnector(uint32_t encoder_id) {
    for (auto& enc : encoders_) {
      if (enc->GetId() == encoder_id) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
        static_cast<FakeDrmEncoder*>(enc.get())->SetSupportsCrtcOverride(true);
      }
    }
    constexpr uint32_t kWritebackConnectorOffset = 100;
    writeback_connectors_.emplace_back(
        std::make_unique<FakeDrmConnector>(this, encoder_id,
                                           /*is_external=*/false, /*width=*/0,
                                           /*height=*/0,
                                           kFakeConnectorBaseId +
                                               kWritebackConnectorOffset +
                                               static_cast<uint32_t>(
                                                   writeback_connectors_
                                                       .size()),
                                           /*index=*/0, /*prop_hook=*/nullptr,
                                           /*is_writeback=*/true));
  }

  void AddEncoder(std::unique_ptr<DrmEncoder> encoder) {
    encoders_.emplace_back(std::move(encoder));
  }

  void AddCrtc(std::unique_ptr<DrmCrtc> crtc) {
    crtcs_.emplace_back(std::move(crtc));
  }

  void AddPlane(std::unique_ptr<DrmPlane> plane) {
    planes_.emplace_back(std::move(plane));
  }

  FakeDrmConnector* AddTypedConnector(uint32_t connector_id,
                                      uint32_t connector_type,
                                      uint32_t connector_type_id,
                                      bool is_external, uint32_t index = 0) {
    auto conn = std::make_unique<FakeDrmConnector>(this, connector_id,
                                                   is_external,
                                                   kFakeConnectorMmWidth,
                                                   kFakeConnectorMmHeight,
                                                   connector_id, index);
    conn->InitRawConnector(connector_type, connector_type_id);
    auto* ptr = conn.get();
    if (connector_type == DRM_MODE_CONNECTOR_WRITEBACK) {
      AddWritebackConnector(std::move(conn));
    } else {
      AddConnector(std::move(conn));
    }
    return ptr;
  }

  struct PipelineResources {
    FakeDrmConnector* connector = nullptr;
    FakeDrmCrtc* crtc = nullptr;
    FakeDrmPlane* primary_plane = nullptr;
  };

  PipelineResources AddPipelineResourcesTyped(
      std::vector<DrmMode> modes, bool is_external = false,
      std::optional<uint32_t> custom_res_index = std::nullopt) {
    const uint32_t res_index = custom_res_index.value_or(next_id_);
    auto encoder = std::make_unique<FakeDrmEncoder>(/*id=*/next_id_,
                                                    /*crtc_id=*/next_id_ + 1);
    encoder->InitRawEncoder(kFakeAllCrtcsMask);
    AddEncoder(std::move(encoder));
    auto crtc = std::make_unique<FakeDrmCrtc>(/*id=*/next_id_ + 1);
    auto* crtc_ptr = crtc.get();
    AddCrtc(std::move(crtc));
    auto connector = std::make_unique<
        FakeDrmConnector>(this,
                          /*encoder_id=*/next_id_, is_external,
                          kFakeConnectorMmWidth, kFakeConnectorMmHeight,
                          kFakeConnectorBaseId + next_id_, res_index,
                          [this](uint32_t obj_id, const std::string& prop_name,
                                 uint32_t prop_id, uint32_t flags,
                                 uint64_t val) {
                            RegisterFakeObjectProperty(obj_id, prop_name,
                                                       prop_id, flags, val);
                          });
    connector->SetModes(std::move(modes));
    auto* connector_ptr = connector.get();
    AddConnector(std::move(connector));
    auto plane = std::make_unique<FakeDrmPlane>(*this, DRM_PLANE_TYPE_PRIMARY,
                                                /*is_valid=*/true,
                                                kFakePlaneBaseId + next_id_);
    auto* plane_ptr = plane.get();
    AddPlane(std::move(plane));
    ++next_id_;
    return {connector_ptr, crtc_ptr, plane_ptr};
  }

  FakeDrmConnector* AddPipelineResources(bool is_external = false) {
    return AddPipelineResourcesWithModes({CreateFakeDrmMode()}, is_external);
  }

  FakeDrmConnector* AddPipelineResourcesAtIndex(uint32_t res_index,
                                                bool is_external = false) {
    return AddPipelineResourcesWithModes({CreateFakeDrmMode()}, is_external,
                                         res_index);
  }

  FakeDrmConnector* AddPipelineResourcesWithModes(
      std::vector<DrmMode> modes, bool is_external = false,
      std::optional<uint32_t> custom_res_index = std::nullopt) {
    return AddPipelineResourcesTyped(std::move(modes), is_external,
                                     custom_res_index)
        .connector;
  }

 protected:
  DrmModeResUnique GetResources() const override {
    if (get_resources_hook_) {
      get_resources_hook_();
    }
    if (resource_connector_ids_.empty()) {
      return DrmDevice::GetResources();
    }
    auto* res = new drmModeRes{};
    auto* ids = new uint32_t[resource_connector_ids_.size()];
    std::memcpy(ids, resource_connector_ids_.data(),
                resource_connector_ids_.size() * sizeof(uint32_t));
    res->count_connectors = static_cast<int>(resource_connector_ids_.size());
    res->connectors = ids;
    return {res, [](drmModeRes* it) {
              delete[] it->connectors;
              delete it;
            }};
  }

  DrmModeObjectPropertiesUnique GetObjectProperties(
      uint32_t obj_id, uint32_t obj_type) const override {
    auto err_it = get_object_properties_failure_errno_.find(obj_id);
    if (err_it != get_object_properties_failure_errno_.end()) {
      errno = err_it->second;
      return {};
    }
    return DrmDevice::GetObjectProperties(obj_id, obj_type);
  }

  std::unique_ptr<DrmConnector> CreateConnectorInstance(
      uint32_t connector_id) override {
    auto conn = std::make_unique<
        FakeDrmConnector>(this,
                          /*encoder_id=*/connector_id,
                          /*is_external=*/true, kFakeConnectorMmWidth,
                          kFakeConnectorMmHeight, connector_id, /*index=*/0,
                          [this](uint32_t obj_id, const std::string& prop_name,
                                 uint32_t prop_id, uint32_t flags,
                                 uint64_t val) {
                            RegisterFakeObjectProperty(obj_id, prop_name,
                                                       prop_id, flags, val);
                          });
    conn->InitRawConnector(DRM_MODE_CONNECTOR_DisplayPort);
    conn->SetModes({CreateFakeDrmMode()});
    if (connector_config_callback_) {
      connector_config_callback_(*conn);
    }
    return conn;
  }

  int CommitAtomicReset(drmModeAtomicReq& pset) override {
    last_reset_req_values_.clear();
    for (const auto& item : GetAtomicReqItems(&pset)) {
      last_reset_req_values_[{item.object_id, item.property_id}] = item.value;
      if (item.property_id == kFakeContentProtectionPropId) {
        auto it = fake_properties_.find({item.object_id, "Content Protection"});
        if (it != fake_properties_.end()) {
          it->second.value = item.value;
        }
      }
    }
    if (reset_commit_hook_) {
      reset_commit_hook_();
    }
    return 0;
  }

 private:
  uint32_t next_id_ = 0;
  mutable uint32_t next_blob_id_ = kFakeBlobBaseId;
  mutable std::deque<uint32_t> blob_ids_;
  bool allow_blob_creation_ = true;
  bool allow_dumb_buffer_ = true;
  uint8_t dumb_buffer_fill_byte_ = 0;
  FakeAtomicCommitSink* fake_sink_ = nullptr;
  FakeDrmFbImporter* fake_importer_ = nullptr;
  std::map<std::pair<uint32_t, std::string>, FakePropertyDef> fake_properties_;
  std::map<uint32_t, int> get_connector_failure_errno_;
  std::map<uint32_t, FakeRawConnectorSpec> fake_raw_connectors_;
  std::map<uint32_t, int> get_object_properties_failure_errno_;
  std::function<void(uint32_t)> get_connector_hook_;
  std::function<void()> get_resources_hook_;
  std::function<void()> reset_commit_hook_;
  std::vector<uint32_t> resource_connector_ids_;
  ConnectorConfigCallback connector_config_callback_;
  std::map<std::pair<uint32_t, uint32_t>, uint64_t> last_reset_req_values_;
};

inline void FakeDrmConnector::SetLinkStatusPropertyValue(uint64_t value) {
  InitFakeDrmProperty(link_status_property_, connector_id_,
                      kFakeLinkStatusPropId, "link-status", DRM_MODE_PROP_ENUM,
                      value);
  if (prop_hook_) {
    prop_hook_(connector_id_, "link-status", kFakeLinkStatusPropId,
               DRM_MODE_PROP_ENUM, value);
  }
}

inline void FakeDrmConnector::SetCrtcIdPropertyValue(uint64_t value) {
  InitFakeDrmProperty(crtc_id_property_, connector_id_,
                      kFakeConnectorCrtcPropId, "CRTC_ID", DRM_MODE_PROP_OBJECT,
                      value);
  if (prop_hook_) {
    prop_hook_(connector_id_, "CRTC_ID", kFakeConnectorCrtcPropId,
               DRM_MODE_PROP_OBJECT, value);
  }
}

}  // namespace android::drm_hwcomposer
