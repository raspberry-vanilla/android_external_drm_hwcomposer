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

#include "drm/DrmHwc.h"

#include <gtest/gtest.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <xf86drmMode.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <android-base/file.h>
#ifdef ANDROID
#include <android/log.h>
#endif
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>

#include "backend/GenericBackend.h"
#include "bufferinfo/BufferInfo.h"
#include "compositor/DisplayInfo.h"
#include "compositor/HdcpController.h"
#include "compositor/LayerData.h"
#include "drm/AtomicStateManager.h"
#include "drm/CommitStatus.h"
#include "drm/DrmAtomicStateManager.h"
#include "drm/DrmDisplayPipeline.h"
#include "drm/DrmMode.h"
#include "drm/DrmTestUtils.h"
#include "drm/ResourceManager.h"
#include "drm/UEventListener.h"
#include "early_animation/EarlyBootAnimation.h"
#include "hwc/HwcDisplay.h"
#include "hwc/HwcDisplayConfigs.h"
#include "hwc/HwcLayer.h"
#include "hwc3/ClientDestroySync.h"
#include "utils/TestUtils.h"
#include "utils/UEvent.h"
#include "utils/fd.h"
#include "utils/properties.h"

namespace android::drm_hwcomposer {

namespace {

constexpr uint32_t kSharedCrtcId = 20;
constexpr uint32_t kSharedPlaneId = 30;
constexpr uint32_t kFirstEncoderId = 10;
constexpr uint32_t kSecondEncoderId = 11;
constexpr uint32_t kFirstConnectorId = 100;
constexpr uint32_t kSecondConnectorId = 101;
constexpr uint32_t kTestAnimWidth = 4;
constexpr uint32_t kTestAnimHeight = 4;
constexpr uint32_t kTestAnimFps = 240;
constexpr uint32_t kTestRefresh60Hz = 60;
constexpr uint32_t kTestRefresh120Hz = 120;
constexpr size_t kTestBytesPerPixel = 4;
constexpr uint8_t kTestPixelByte = 0x33;

class RecordingDrmHwc : public DrmHwc {
 public:
  bool HasCallback() const override {
    return true;
  }
  void SendVsyncEventToClient(DisplayHandle /*display_handle*/,
                              int64_t /*timestamp*/,
                              uint32_t /*vsync_period*/) const override {
  }
  void SendVsyncPeriodTimingChangedEventToClient(
      DisplayHandle /*display_handle*/, int64_t /*timestamp*/) const override {
  }
  void SendRefreshEventToClient(DisplayHandle display_handle) override {
    {
      std::lock_guard<std::mutex> lock(callback_mutex);
      refresh_events.push_back(display_handle);
    }
    callback_cv.notify_all();
  }
  void SendHotplugEventToClient(DisplayHandle display_handle,
                                DisplayStatus display_status) override {
    hotplug_events.emplace_back(display_handle, display_status);
  }
  void SendHdcpLevelsChangedEventToClient(
      DisplayHandle display_handle,
      std::optional<HdcpContentType> current_hdcp_level) override {
    {
      std::lock_guard<std::mutex> lock(callback_mutex);
      hdcp_events.emplace_back(display_handle, current_hdcp_level);
    }
    callback_cv.notify_all();
  }
  void PrepareExplicitHdcpStart(DisplayHandle display_handle) override {
    prepared_hdcp_starts.push_back(display_handle);
  }

  bool WaitForRefreshEventCount(size_t expected_count) {
    constexpr auto kWaitTimeout = std::chrono::milliseconds(2000);
    std::unique_lock<std::mutex> lock(callback_mutex);
    return callback_cv.wait_for(lock, kWaitTimeout, [this, expected_count]() {
      return refresh_events.size() >= expected_count;
    });
  }

  bool WaitForHdcpEventCount(size_t expected_count) {
    constexpr auto kWaitTimeout = std::chrono::milliseconds(2000);
    std::unique_lock<std::mutex> lock(callback_mutex);
    return callback_cv.wait_for(lock, kWaitTimeout, [this, expected_count]() {
      return hdcp_events.size() >= expected_count;
    });
  }

  void ClearRefreshEvents() {
    std::lock_guard<std::mutex> lock(callback_mutex);
    refresh_events.clear();
  }

  void ClearHdcpEvents() {
    std::lock_guard<std::mutex> lock(callback_mutex);
    hdcp_events.clear();
  }

  std::vector<DisplayHandle> refresh_events;
  std::vector<std::pair<DisplayHandle, DisplayStatus>> hotplug_events;
  std::vector<std::pair<DisplayHandle, std::optional<HdcpContentType>>>
      hdcp_events;
  std::vector<DisplayHandle> prepared_hdcp_starts;
  std::mutex callback_mutex;
  std::condition_variable callback_cv;
};

}  // namespace

struct DrmHwcTest : public ::testing::Test {
  static void WriteValidRawAnimationFile(int fd, uint32_t num_frames = 2,
                                         uint32_t fps = kTestAnimFps) {
    struct PackedHeader {
      char magic[4];
      uint32_t width;
      uint32_t height;
      uint32_t fps;
      uint32_t num_frames;
      uint32_t format;
      uint32_t hold_frame;
      uint32_t hold_duration_ms;
    } __attribute__((packed));

    PackedHeader hdr{};
    std::memcpy(hdr.magic, "RAWF", sizeof(hdr.magic));
    hdr.width = kTestAnimWidth;
    hdr.height = kTestAnimHeight;
    hdr.fps = fps;
    hdr.num_frames = num_frames;
    hdr.format = DRM_FORMAT_ARGB8888;
    hdr.hold_frame = 0;
    hdr.hold_duration_ms = 0;

    std::vector<uint8_t> pixels(static_cast<size_t>(hdr.width) * hdr.height *
                                    kTestBytesPerPixel * num_frames,
                                kTestPixelByte);
    ASSERT_EQ(write(fd, &hdr, sizeof(hdr)),
              static_cast<ssize_t>(sizeof(hdr)));
    ASSERT_EQ(write(fd, pixels.data(), pixels.size()),
              static_cast<ssize_t>(pixels.size()));
  }

  void SetUp() override {
    fake_device = std::make_unique<FakeDrmDevice>(&hwc.GetResMan());
    fake_device->GetFakeAtomicCommitSink()->SetDriveStateManager(true);
  }

  void TearDown() override {
    hwc.DeinitDisplays();
  }

  std::shared_ptr<DrmDisplayPipeline> CreatePipeline(
      bool is_external = false) const {
    fake_device->AddPipelineResources(is_external);
    return CreatePipeline(*fake_device->GetConnectors().back());
  }

  std::shared_ptr<DrmDisplayPipeline> CreatePipeline(DrmConnector& conn) const {
    return fake_device->GetBackend().CreatePipeline(conn);
  }

  void AddDeviceToResMan(std::unique_ptr<DrmDevice> dev) {
    hwc.GetResMan().drms_.emplace_back(std::move(dev));
  }

  void RunUpdateFrontendDisplays() {
    hwc.GetResMan().UpdateFrontendDisplays();
  }

  size_t GetAttachedPipelineCount(DrmConnector* conn) {
    return hwc.GetResMan().attached_pipelines_.count(conn);
  }

  void ResetResManDevices() {
    hwc.GetResMan().CancelDelayedEdidRecovery();
    hwc.GetResMan().CancelDeferredHotplugSettle();
    hwc.GetResMan().DetachAllFrontendDisplays();
    hwc.GetResMan().drms_.clear();
  }

  std::shared_ptr<DrmDisplayPipeline> CreatePipelineWithModes(
      std::vector<DrmMode> modes, bool is_external = false) const {
    fake_device->AddPipelineResourcesWithModes(std::move(modes), is_external);
    return fake_device->GetBackend().CreatePipeline(
        *fake_device->GetConnectors().back());
  }

  ScopedTestProperty reset_bootanim_completed{"vendor.hwc.bootanim.completed",
                                              ""};
  void TriggerDelayedEdidRecovery() {
    hwc.GetResMan().MaybeScheduleDelayedEdidRecovery();
  }

  void WaitDelayedEdidRecovery() {
    constexpr int kPollSleepMs = 10;
    while (true) {
      {
        std::scoped_lock lock(hwc.GetResMan().edid_recovery_mutex_);
        if (!hwc.GetResMan().edid_recovery_pending_) {
          break;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(kPollSleepMs));
    }
    hwc.GetResMan().CancelDelayedEdidRecovery();
  }

  void WaitDeferredHotplugSettle() {
    constexpr int kPollSleepMs = 10;
    while (true) {
      {
        std::scoped_lock lock(hwc.GetResMan().deferred_settle_mutex_);
        if (!hwc.GetResMan().deferred_settle_pending_) {
          break;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(kPollSleepMs));
    }
    hwc.GetResMan().CancelDeferredHotplugSettle();
  }

  void ReloadPropertiesForTest() {
    hwc.hdcp_on_hotplug_enabled_ = Properties::EnableHdcpOnHotplug();
  }

  void InitResManForTest() {
    hwc.GetResMan().Init();
  }

  void StartUEventListenerForTest(std::unique_ptr<UEvent> uevent) {
    hwc.GetResMan().StartUEventListener(std::move(uevent));
  }

  bool InvokeHandleUEventHotplugForTest(
      const UEventListener::HotplugEvent& event) {
    return hwc.GetResMan().HandleUEventHotplug(event);
  }

  void DeInitResManForTest() {
    hwc.GetResMan().DeInit();
  }

  bool AreMainAndDisplaysLocksHeld() {
    bool main_held = false;
    bool displays_held = false;
    std::thread probe([this, &main_held, &displays_held]() {
      const std::unique_lock<std::mutex>
          main_lock(hwc.GetResMan().GetMainLock(), std::try_to_lock);
      main_held = !main_lock.owns_lock();
      const std::shared_lock<std::shared_mutex>
          displays_lock(hwc.displays_mutex_, std::try_to_lock);
      displays_held = !displays_lock.owns_lock();
    });
    probe.join();
    return main_held && displays_held;
  }

  static void SetDeviceFactoryHook(
      ResourceManager& res_man,
      std::function<std::unique_ptr<DrmDevice>(const std::string&, uint32_t)>
          hook) {
    res_man.device_factory_hook_ = std::move(hook);
  }

  static constexpr uint32_t kDefaultEdpConnId = 100;
  static constexpr uint32_t kDefaultDpConnId = 101;

  void InitStandardNativePorts(uint32_t edp_id = kDefaultEdpConnId,
                               uint32_t dp_id = kDefaultDpConnId) const {
    fake_device->AddTypedConnector(edp_id, DRM_MODE_CONNECTOR_eDP, 1,
                                   /*is_external=*/false, 0);
    fake_device->AddTypedConnector(dp_id, DRM_MODE_CONNECTOR_DisplayPort, 1,
                                   /*is_external=*/true, 1);
    fake_device->InitializeConnectorPorts();
  }

  DrmConnector* FindConnectorById(uint32_t id) const {
    for (const auto& conn : fake_device->GetConnectors()) {
      if (conn->GetId() == id) {
        return conn.get();
      }
    }
    return nullptr;
  }

  void AddFakeWritebackPipelineResources() const {
    constexpr uint32_t kWbEncoderId = 50;
    constexpr uint32_t kWbCrtcId = 51;
    constexpr uint32_t kWbConnId = 150;
    constexpr uint32_t kWbPlaneId = 350;
    auto wb_encoder = std::make_unique<FakeDrmEncoder>(kWbEncoderId, kWbCrtcId);
    wb_encoder->InitRawEncoder(kFakeAllCrtcsMask);
    fake_device->AddEncoder(std::move(wb_encoder));
    fake_device->AddCrtc(std::make_unique<FakeDrmCrtc>(kWbCrtcId));
    auto wb_conn = std::make_unique<FakeDrmConnector>(fake_device.get(),
                                                      kWbEncoderId,
                                                      /*is_external=*/true,
                                                      kFakeConnectorMmWidth,
                                                      kFakeConnectorMmHeight,
                                                      kWbConnId);
    wb_conn->InitRawConnector(DRM_MODE_CONNECTOR_WRITEBACK);
    fake_device->AddWritebackConnector(std::move(wb_conn));
    fake_device->AddPlane(
        std::make_unique<FakeDrmPlane>(*fake_device, DRM_PLANE_TYPE_PRIMARY,
                                       /*is_valid=*/true, kWbPlaneId));
  }

  std::unique_ptr<FakeDrmDevice> fake_device;
  RecordingDrmHwc hwc;
};

// TODO: GoogleTest wraps argument passed to ASSERT_* inside a helper type,
//       which makes it diffcult for clang-tidy to follow. Create a helper
//       macro to avoid this.
// NOLINTBEGIN(bugprone-unchecked-optional-access)

TEST_F(DrmHwcTest, BindAndUnbindPrimaryDisplayTransitionsToHeadless) {
  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  ASSERT_NE(primary_pipe, nullptr);

  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();
  hwc.FlushHotplugEvents();

  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const auto& primary = get_display_result->Get();
    EXPECT_FALSE(primary.IsInHeadlessMode());
  }
  ASSERT_EQ(hwc.hotplug_events.size(), 1U);
  EXPECT_EQ(hwc.hotplug_events[0],
            std::make_pair(DisplayHandle{kPrimaryDisplay},
                           DrmHwc::DisplayStatus::kConnected));

  hwc.hotplug_events.clear();
  EXPECT_TRUE(hwc.UnbindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();
  hwc.FlushHotplugEvents();

  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const auto& primary = get_display_result->Get();
    EXPECT_TRUE(primary.IsInHeadlessMode());
  }
  ASSERT_EQ(hwc.hotplug_events.size(), 1U);
  EXPECT_EQ(hwc.hotplug_events[0],
            std::make_pair(DisplayHandle{kPrimaryDisplay},
                           DrmHwc::DisplayStatus::kConnected));
}

TEST_F(DrmHwcTest, BindAndUnbindExternalDisplayAlongsidePrimary) {
  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  auto external_pipe = CreatePipeline(/*is_external=*/true);
  ASSERT_NE(primary_pipe, nullptr);
  ASSERT_NE(external_pipe, nullptr);

  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  EXPECT_TRUE(hwc.BindDisplay(external_pipe));
  hwc.FinalizeDisplayBinding();
  hwc.FlushHotplugEvents();

  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const auto& primary = get_display_result->Get();
    EXPECT_FALSE(primary.IsInHeadlessMode());
  }
  {
    auto get_display_result = hwc.GetConstDisplay(1);
    ASSERT_TRUE(get_display_result);
    const auto& display = get_display_result->Get();
    EXPECT_FALSE(display.IsInHeadlessMode());
  }
  ASSERT_EQ(hwc.hotplug_events.size(), 2U);
  EXPECT_EQ(hwc.hotplug_events[0],
            std::make_pair(DisplayHandle{kPrimaryDisplay},
                           DrmHwc::DisplayStatus::kConnected));
  EXPECT_EQ(hwc.hotplug_events[1],
            std::make_pair(DisplayHandle{1},
                           DrmHwc::DisplayStatus::kConnected));

  // Unbinding the external display removes display 1 while keeping primary.
  hwc.hotplug_events.clear();
  EXPECT_TRUE(hwc.UnbindDisplay(external_pipe));
  hwc.FinalizeDisplayBinding();
  hwc.FlushHotplugEvents();

  ASSERT_TRUE(hwc.GetConstDisplay(kPrimaryDisplay));
  ASSERT_FALSE(hwc.GetConstDisplay(1));
  ASSERT_EQ(hwc.hotplug_events.size(), 1U);
  EXPECT_EQ(hwc.hotplug_events[0],
            std::make_pair(DisplayHandle{1},
                           DrmHwc::DisplayStatus::kDisconnected));

  EXPECT_TRUE(hwc.UnbindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();
}

TEST_F(DrmHwcTest, ActiveDisplayCountsAndDumpState) {
  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  auto external_pipe = CreatePipeline(/*is_external=*/true);
  ASSERT_NE(primary_pipe, nullptr);
  ASSERT_NE(external_pipe, nullptr);

  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  EXPECT_TRUE(hwc.BindDisplay(external_pipe));
  hwc.FinalizeDisplayBinding();
  hwc.FlushHotplugEvents();

  {
    auto get_display_result = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_display_result);
    auto& display = get_display_result->Get();
    EXPECT_EQ(display.SetPowerMode(HwcDisplay::PowerMode::kOn),
              HwcDisplay::Error::kNone);
  }

  const auto counts = hwc.PullActiveDisplayCounts();
  EXPECT_EQ(counts.num_active_physical_displays, 2);
  EXPECT_EQ(counts.num_active_external_displays, 1);
  EXPECT_EQ(counts.num_virtual_displays, 0);
  EXPECT_FALSE(hwc.DumpState().empty());

  EXPECT_TRUE(hwc.UnbindDisplay(external_pipe));
  EXPECT_TRUE(hwc.UnbindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();
}

TEST_F(DrmHwcTest, HotplugHdcpNegotiationDisabledByDefault) {
  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  auto external_pipe = CreatePipeline(/*is_external=*/true);

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
  auto* external_connector = static_cast<FakeDrmConnector*>(
      external_pipe->connector->Get());
  external_connector->SetContentProtectionPropertySupported(true);
  external_connector->SetHdcpContentTypePropertySupported(true);

  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  EXPECT_TRUE(hwc.BindDisplay(external_pipe));
  hwc.FinalizeDisplayBinding();
  hwc.FlushHotplugEvents();

  {
    auto get_display_result = hwc.GetConstDisplay(1);
    ASSERT_TRUE(get_display_result);
    const auto& external_display = get_display_result->Get();
    const auto* external_hdcp_controller = external_display.GetHdcpController();
    ASSERT_NE(external_hdcp_controller, nullptr);
    EXPECT_EQ(external_hdcp_controller->GetHdcpState(),
              HdcpController::HdcpState::kUndesired);
  }

  EXPECT_TRUE(hwc.UnbindDisplay(external_pipe));
  EXPECT_TRUE(hwc.UnbindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();
}

TEST_F(DrmHwcTest, HotplugHdcpNegotiationStartsOnlyOnExternalSstDisplays) {
  const ScopedTestProperty
      enable_hdcp_prop("vendor.hwc.drm.enable_hdcp_on_hotplug", "1");
  ReloadPropertiesForTest();
  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  auto external_pipe = CreatePipeline(/*is_external=*/true);

  // Set up HDCP properties
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
  auto* external_connector = static_cast<FakeDrmConnector*>(
      external_pipe->connector->Get());
  external_connector->SetContentProtectionPropertySupported(true);
  external_connector->SetHdcpContentTypePropertySupported(true);

  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
  auto* internal_connector = static_cast<FakeDrmConnector*>(
      primary_pipe->connector->Get());
  internal_connector->SetContentProtectionPropertySupported(true);
  internal_connector->SetHdcpContentTypePropertySupported(true);

  // Bind internal display
  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();
  hwc.FlushHotplugEvents();

  // Verify internal display skips HDCP
  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const auto& primary_display = get_display_result->Get();
    const auto* internal_hdcp_controller = primary_display.GetHdcpController();
    ASSERT_NE(internal_hdcp_controller, nullptr);
    EXPECT_EQ(internal_hdcp_controller->GetHdcpState(),
              HdcpController::HdcpState::kUndesired);
  }

  // Bind external display
  EXPECT_TRUE(hwc.BindDisplay(external_pipe));
  hwc.FinalizeDisplayBinding();
  hwc.FlushHotplugEvents();

  // Verify external display starts HDCP negotiation
  {
    auto get_display_result = hwc.GetConstDisplay(1);
    ASSERT_TRUE(get_display_result);
    const auto& external_display = get_display_result->Get();
    const auto* external_hdcp_controller = external_display.GetHdcpController();
    ASSERT_NE(external_hdcp_controller, nullptr);
    EXPECT_EQ(external_hdcp_controller->GetHdcpState(),
              HdcpController::HdcpState::kDesired);
  }

  EXPECT_TRUE(hwc.UnbindDisplay(external_pipe));
  EXPECT_TRUE(hwc.UnbindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();
}

TEST_F(DrmHwcTest,
       UpdateFrontendDisplaysDetachesDisconnectedBeforeAttachingConnected) {
  auto shared_dev = std::make_unique<FakeDrmDevice>(&hwc.GetResMan());
  auto* shared_dev_ptr = shared_dev.get();
  shared_dev->GetFakeAtomicCommitSink()->SetDriveStateManager(true);

  shared_dev->AddCrtc(std::make_unique<FakeDrmCrtc>(kSharedCrtcId));
  shared_dev->AddPlane(
      std::make_unique<FakeDrmPlane>(*shared_dev, DRM_PLANE_TYPE_PRIMARY,
                                     /*is_valid=*/true, kSharedPlaneId));
  shared_dev->AddEncoder(
      std::make_unique<FakeDrmEncoder>(kFirstEncoderId, kSharedCrtcId));
  shared_dev->AddEncoder(
      std::make_unique<FakeDrmEncoder>(kSecondEncoderId, kSharedCrtcId));

  auto conn0_uptr = std::make_unique<FakeDrmConnector>(shared_dev.get(),
                                                       kFirstEncoderId,
                                                       /*is_external=*/true,
                                                       kFakeConnectorMmWidth,
                                                       kFakeConnectorMmHeight,
                                                       kFirstConnectorId);
  conn0_uptr->SetModes({CreateFakeDrmMode()});
  conn0_uptr->SetConnected(false);
  auto* conn0 = conn0_uptr.get();
  shared_dev->AddConnector(std::move(conn0_uptr));

  auto conn1_uptr = std::make_unique<FakeDrmConnector>(shared_dev.get(),
                                                       kSecondEncoderId,
                                                       /*is_external=*/true,
                                                       kFakeConnectorMmWidth,
                                                       kFakeConnectorMmHeight,
                                                       kSecondConnectorId);
  conn1_uptr->SetModes({CreateFakeDrmMode()});
  conn1_uptr->SetConnected(true);
  auto* conn1 = conn1_uptr.get();
  shared_dev->AddConnector(std::move(conn1_uptr));

  AddDeviceToResMan(std::move(shared_dev));
  RunUpdateFrontendDisplays();
  shared_dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  EXPECT_EQ(GetAttachedPipelineCount(conn0), 0U);
  EXPECT_EQ(GetAttachedPipelineCount(conn1), 1U);

  // Lower-indexed conn0 connects in the same update pass that higher-indexed
  // conn1 disconnects. Detaching conn1 first frees the single shared CRTC so
  // conn0 can bind it.
  conn0->SetConnected(true);
  conn1->SetConnected(false);
  RunUpdateFrontendDisplays();

  EXPECT_EQ(GetAttachedPipelineCount(conn0), 1U);
  EXPECT_EQ(GetAttachedPipelineCount(conn1), 0U);
  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const auto& primary_display = get_display_result->Get();
    EXPECT_FALSE(primary_display.IsInHeadlessMode());
  }

  shared_dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  ResetResManDevices();
}

TEST_F(DrmHwcTest,
       PrimaryDisconnectPromotesSecondaryAndDisconnectsOldHandleFirst) {
  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  auto external_pipe = CreatePipeline(/*is_external=*/true);
  ASSERT_NE(primary_pipe, nullptr);
  ASSERT_NE(external_pipe, nullptr);

  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  EXPECT_TRUE(hwc.BindDisplay(external_pipe));
  hwc.FinalizeDisplayBinding();
  hwc.FlushHotplugEvents();
  ASSERT_EQ(hwc.hotplug_events.size(), 2U);

  // Unbinding primary while external remains connected promotes external to
  // kPrimaryDisplay (handle 0). FlushHotplugEvents must dispatch
  // (1, kDisconnected) before (0, kConnected).
  hwc.hotplug_events.clear();
  EXPECT_TRUE(hwc.UnbindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();
  hwc.FlushHotplugEvents();

  ASSERT_EQ(hwc.hotplug_events.size(), 2U);
  EXPECT_EQ(hwc.hotplug_events[0],
            std::make_pair(DisplayHandle{1},
                           DrmHwc::DisplayStatus::kDisconnected));
  EXPECT_EQ(hwc.hotplug_events[1],
            std::make_pair(DisplayHandle{kPrimaryDisplay},
                           DrmHwc::DisplayStatus::kConnected));

  EXPECT_TRUE(hwc.UnbindDisplay(external_pipe));
  hwc.FinalizeDisplayBinding();
}

TEST_F(DrmHwcTest, EarlyBootAnimationBindStartWaitStopAndRebindLifecycle) {
  TemporaryFile tf;
  WriteValidRawAnimationFile(tf.fd, /*num_frames=*/2);

  ScopedTestProperty enable_prop("vendor.hwc.drm.bootanim.enable", "1");
  ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");
  ScopedTestProperty hold_prop("vendor.hwc.drm.early_boot_hold_ms", "0");
  ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);

  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  ASSERT_NE(primary_pipe, nullptr);

  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  auto* sink = fake_device->GetFakeAtomicCommitSink();
  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const HwcDisplay& primary = get_display_result->Get();
    EXPECT_EQ(primary.GetBootAnimationState(),
              HwcDisplay::BootAnimationState::kActive);
    EXPECT_FALSE(Properties::EarlyBootAnimationCompleted());

    sink->ClearHistory();
  }
  hwc.StartEarlyBootAnimation();
  hwc.WaitForCompletionAndStopEarlyBootAnimation();
  {
    auto get_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    HwcDisplay& primary = get_display_result->Get();

    EXPECT_GE(sink->GetExecuteCommitCount(), 2U);
    EXPECT_TRUE(Properties::EarlyBootAnimationCompleted());
    EXPECT_EQ(primary.GetBootAnimationState(),
              HwcDisplay::BootAnimationState::kCleanup);

    ASSERT_TRUE(primary.CreateLayer(1));
    (void)primary.ValidateStagedComposition();
    EXPECT_EQ(primary.GetBootAnimationState(),
              HwcDisplay::BootAnimationState::kInactive);
  }

  // Simulate UI restart or display rebind after early boot animation completed.
  EXPECT_TRUE(hwc.UnbindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();
  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const HwcDisplay& primary = get_display_result->Get();
    EXPECT_EQ(primary.GetBootAnimationState(),
              HwcDisplay::BootAnimationState::kInactive);

    sink->ClearHistory();
  }
  hwc.StartEarlyBootAnimation();
  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const HwcDisplay& primary = get_display_result->Get();

    EXPECT_EQ(sink->GetExecuteCommitCount(), 0U);
    EXPECT_EQ(primary.GetBootAnimationState(),
              HwcDisplay::BootAnimationState::kInactive);
  }
}

TEST_F(DrmHwcTest,
       StartEarlyBootAnimationOnHeadlessPrimaryMarksCompletedAndStaysInactive) {
  ScopedTestProperty enable_prop("vendor.hwc.drm.bootanim.enable", "1");
  ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");

  hwc.FinalizeDisplayBinding();
  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const HwcDisplay& primary = get_display_result->Get();
    ASSERT_TRUE(primary.IsInHeadlessMode());
    EXPECT_EQ(primary.GetBootAnimationState(),
              HwcDisplay::BootAnimationState::kInactive);
  }

  hwc.StartEarlyBootAnimation();
  EXPECT_TRUE(Properties::EarlyBootAnimationCompleted());

  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    EXPECT_EQ(get_display_result->Get().GetBootAnimationState(),
              HwcDisplay::BootAnimationState::kInactive);
  }
}

TEST_F(DrmHwcTest,
       StartEarlyBootAnimationOnExternalPrimaryMarksCompletedAndStaysInactive) {
  TemporaryFile tf;
  WriteValidRawAnimationFile(tf.fd, /*num_frames=*/2);

  ScopedTestProperty enable_prop("vendor.hwc.drm.bootanim.enable", "1");
  ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");
  ScopedTestProperty hold_prop("vendor.hwc.drm.early_boot_hold_ms", "0");
  ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);

  auto external_pipe = CreatePipeline(/*is_external=*/true);
  ASSERT_NE(external_pipe, nullptr);

  EXPECT_TRUE(hwc.BindDisplay(external_pipe));
  hwc.FinalizeDisplayBinding();

  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const HwcDisplay& primary = get_display_result->Get();
    EXPECT_FALSE(primary.IsInHeadlessMode());
    EXPECT_EQ(primary.GetBootAnimationState(),
              HwcDisplay::BootAnimationState::kInactive);
  }
  EXPECT_FALSE(Properties::EarlyBootAnimationCompleted());

  auto* sink = fake_device->GetFakeAtomicCommitSink();
  sink->ClearHistory();

  hwc.StartEarlyBootAnimation();
  EXPECT_TRUE(Properties::EarlyBootAnimationCompleted());
  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    EXPECT_EQ(get_display_result->Get().GetBootAnimationState(),
              HwcDisplay::BootAnimationState::kInactive);
  }
  EXPECT_EQ(sink->GetExecuteCommitCount(), 0U);
}

TEST_F(DrmHwcTest, ReinitPrimaryDisplayBeforeStartPreservesBootAnimation) {
  TemporaryFile tf;
  WriteValidRawAnimationFile(tf.fd, /*num_frames=*/2);

  ScopedTestProperty enable_prop("vendor.hwc.drm.bootanim.enable", "1");
  ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");
  ScopedTestProperty hold_prop("vendor.hwc.drm.early_boot_hold_ms", "0");
  ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);

  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  ASSERT_NE(primary_pipe, nullptr);

  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  {
    auto get_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    HwcDisplay& primary = get_display_result->Get();
    EXPECT_EQ(primary.GetBootAnimationState(),
              HwcDisplay::BootAnimationState::kActive);
    EXPECT_FALSE(Properties::EarlyBootAnimationCompleted());

    // Re-initializing primary before StartEarlyBootAnimation() must keep
    // boot_animation_ intact and must not mark vendor.hwc.bootanim.completed=1.
    primary.SetPipeline(primary_pipe);
    EXPECT_EQ(primary.GetBootAnimationState(),
              HwcDisplay::BootAnimationState::kActive);
    EXPECT_FALSE(Properties::EarlyBootAnimationCompleted());
  }

  auto* sink = fake_device->GetFakeAtomicCommitSink();
  sink->ClearHistory();

  hwc.StartEarlyBootAnimation();
  hwc.WaitForCompletionAndStopEarlyBootAnimation();

  EXPECT_GE(sink->GetExecuteCommitCount(), 2U);
  EXPECT_TRUE(Properties::EarlyBootAnimationCompleted());

  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const HwcDisplay& primary = get_display_result->Get();
    EXPECT_EQ(primary.GetBootAnimationState(),
              HwcDisplay::BootAnimationState::kCleanup);
  }
}

TEST_F(DrmHwcTest,
       StartEarlyBootAnimationContinuesWhenBestConfigSwitchFails) {
  TemporaryFile tf;
  WriteValidRawAnimationFile(tf.fd, /*num_frames=*/2);

  ScopedTestProperty enable_prop("vendor.hwc.drm.bootanim.enable", "1");
  ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");
  ScopedTestProperty hold_prop("vendor.hwc.drm.early_boot_hold_ms", "0");
  ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);

  // Provide 60Hz preferred and 120Hz candidate so Start() attempts SetConfig().
  auto primary_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60"),
       CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh120Hz, 0, "1080p120")},
      /*is_external=*/false);
  ASSERT_NE(primary_pipe, nullptr);

  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  ConfigId preferred_id = 0;
  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const HwcDisplay& primary = get_display_result->Get();
    ASSERT_NE(primary.GetCurrentConfig(), nullptr);
    preferred_id = primary.GetCurrentConfig()->id;
  }
  ASSERT_NE(preferred_id, 0);

  auto* sink = fake_device->GetFakeAtomicCommitSink();
  sink->ClearHistory();
  // Fail only the first commit (SetConfig to 120Hz), then let frame commits
  // succeed on the existing 60Hz config.
  sink->SetExecuteCommitHook(
      [sink](
          const std::vector<std::pair<AtomicStateManager*, AtomicCommitArgs>>&
              /*args*/) {
        sink->SetExecuteCommitHook(nullptr);
        return CommitStatusOr<
            std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>>>(
            CommitStatus::Failure(-EINVAL));
      });

  hwc.StartEarlyBootAnimation();
  hwc.WaitForCompletionAndStopEarlyBootAnimation();

  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const HwcDisplay& primary = get_display_result->Get();

    ASSERT_NE(primary.GetCurrentConfig(), nullptr);
    EXPECT_EQ(primary.GetCurrentConfig()->id, preferred_id);
    // 1 failed SetConfig commit + at least 2 presented animation frames.
    EXPECT_GE(sink->GetExecuteCommitCount(), 3U);
    EXPECT_TRUE(Properties::EarlyBootAnimationCompleted());
    EXPECT_EQ(primary.GetBootAnimationState(),
              HwcDisplay::BootAnimationState::kCleanup);
  }
}

TEST_F(DrmHwcTest,
       SecondaryDisplayInitSetConfigFailurePreservesPrimaryBootAnimation) {
  TemporaryFile tf;
  WriteValidRawAnimationFile(tf.fd, /*num_frames=*/2);

  ScopedTestProperty enable_prop("vendor.hwc.drm.bootanim.enable", "1");
  ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");
  ScopedTestProperty hold_prop("vendor.hwc.drm.early_boot_hold_ms", "0");
  ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);

  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  auto secondary_pipe = CreatePipeline(/*is_external=*/false);
  ASSERT_NE(primary_pipe, nullptr);
  ASSERT_NE(secondary_pipe, nullptr);

  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));

  auto* sink = fake_device->GetFakeAtomicCommitSink();
  // Fail only the secondary display's initial SetConfig() commit during Init().
  sink->SetExecuteCommitHook(
      [sink](
          const std::vector<std::pair<AtomicStateManager*, AtomicCommitArgs>>&
              /*args*/) {
        sink->SetExecuteCommitHook(nullptr);
        return CommitStatusOr<
            std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>>>(
            CommitStatus::Failure(-EINVAL));
      });

  EXPECT_TRUE(hwc.BindDisplay(secondary_pipe));
  hwc.FinalizeDisplayBinding();

  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const auto& primary = get_display_result->Get();
    EXPECT_EQ(primary.GetBootAnimationState(),
              HwcDisplay::BootAnimationState::kActive);
    EXPECT_FALSE(Properties::EarlyBootAnimationCompleted());
  }

  sink->ClearHistory();
  hwc.StartEarlyBootAnimation();
  hwc.WaitForCompletionAndStopEarlyBootAnimation();

  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const auto& primary = get_display_result->Get();

    EXPECT_GE(sink->GetExecuteCommitCount(), 2U);
    EXPECT_TRUE(Properties::EarlyBootAnimationCompleted());
    EXPECT_EQ(primary.GetBootAnimationState(),
              HwcDisplay::BootAnimationState::kCleanup);
  }
}

TEST_F(DrmHwcTest, ZeroModeExternalConnectorIsIgnoredDuringHotplug) {
  auto dev = std::make_unique<FakeDrmDevice>(&hwc.GetResMan());
  auto* dev_ptr = dev.get();
  dev->GetFakeAtomicCommitSink()->SetDriveStateManager(true);

  dev->AddCrtc(std::make_unique<FakeDrmCrtc>(kSharedCrtcId));
  dev->AddPlane(std::make_unique<FakeDrmPlane>(*dev, DRM_PLANE_TYPE_PRIMARY,
                                               /*is_valid=*/true,
                                               kSharedPlaneId));
  dev->AddEncoder(
      std::make_unique<FakeDrmEncoder>(kFirstEncoderId, kSharedCrtcId));

  // External connector reports connected with 0 valid modes (e.g. transient DP
  // AUX / DDC timeout on initial HPD).
  auto
      ext_conn_uptr = std::make_unique<FakeDrmConnector>(dev.get(),
                                                         kFirstEncoderId,
                                                         /*is_external=*/true,
                                                         kFakeConnectorMmWidth,
                                                         kFakeConnectorMmHeight,
                                                         kFirstConnectorId);
  ext_conn_uptr->SetModes({});
  ext_conn_uptr->SetConnected(true);
  auto* ext_conn = ext_conn_uptr.get();
  dev->AddConnector(std::move(ext_conn_uptr));

  AddDeviceToResMan(std::move(dev));
  hwc.hotplug_events.clear();
  RunUpdateFrontendDisplays();
  hwc.FlushHotplugEvents();

  // The 0-mode external connector must not be recorded in attached_pipelines_
  // or bound as a fake 1024x768 HEADLESS-MODE external display.
  EXPECT_EQ(GetAttachedPipelineCount(ext_conn), 0U);
  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const auto& display = get_display_result->Get();
    EXPECT_TRUE(display.IsInHeadlessMode());
  }

  dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  ResetResManDevices();
}

TEST_F(DrmHwcTest, ExternalConnectorBindsOnRetryAfterZeroModeHotplug) {
  auto dev = std::make_unique<FakeDrmDevice>(&hwc.GetResMan());
  auto* dev_ptr = dev.get();
  dev->GetFakeAtomicCommitSink()->SetDriveStateManager(true);

  dev->AddCrtc(std::make_unique<FakeDrmCrtc>(kSharedCrtcId));
  dev->AddPlane(std::make_unique<FakeDrmPlane>(*dev, DRM_PLANE_TYPE_PRIMARY,
                                               /*is_valid=*/true,
                                               kSharedPlaneId));
  dev->AddEncoder(
      std::make_unique<FakeDrmEncoder>(kFirstEncoderId, kSharedCrtcId));

  auto
      ext_conn_uptr = std::make_unique<FakeDrmConnector>(dev.get(),
                                                         kFirstEncoderId,
                                                         /*is_external=*/true,
                                                         kFakeConnectorMmWidth,
                                                         kFakeConnectorMmHeight,
                                                         kFirstConnectorId);
  ext_conn_uptr->SetModes({});
  ext_conn_uptr->SetConnected(true);
  auto* ext_conn = ext_conn_uptr.get();
  dev->AddConnector(std::move(ext_conn_uptr));

  AddDeviceToResMan(std::move(dev));
  RunUpdateFrontendDisplays();
  hwc.FlushHotplugEvents();
  ASSERT_EQ(GetAttachedPipelineCount(ext_conn), 0U);

  // When a follow-up hotplug arrives after EDID/mode probing succeeds,
  // ResourceManager must bind the connector and expose its real mode.
  ext_conn->SetModes({CreateFakeDrmMode()});
  hwc.hotplug_events.clear();
  RunUpdateFrontendDisplays();
  hwc.FlushHotplugEvents();

  EXPECT_EQ(GetAttachedPipelineCount(ext_conn), 1U);
  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const auto& display = get_display_result->Get();
    EXPECT_FALSE(display.IsInHeadlessMode());
    EXPECT_EQ(display.GetSize(),
              std::make_pair(uint32_t{kFakeDefaultModeWidth},
                             uint32_t{kFakeDefaultModeHeight}));
  }

  dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  ResetResManDevices();
}

TEST_F(DrmHwcTest, HotplugEventQueuePreservesConnectBeforeLinkTrainingFailed) {
  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  auto external_pipe = CreatePipeline(/*is_external=*/true);
  ASSERT_NE(primary_pipe, nullptr);
  ASSERT_NE(external_pipe, nullptr);

  // Simulate ResourceManager::ProcessHotplugForConnector attaching an external
  // display whose link-status is immediately BAD in the same hotplug pass:
  // BindDisplay() queues (1, kConnected) and NotifyDisplayLinkStatus() queues
  // (1, kLinkTrainingFailed) before FlushHotplugEvents() runs.
  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  EXPECT_TRUE(hwc.BindDisplay(external_pipe));
  hwc.FinalizeDisplayBinding();
  hwc.NotifyDisplayLinkStatus(external_pipe);
  hwc.FlushHotplugEvents();

  ASSERT_EQ(hwc.hotplug_events.size(), 3U);
  EXPECT_EQ(hwc.hotplug_events[0],
            std::make_pair(DisplayHandle{kPrimaryDisplay},
                           DrmHwc::DisplayStatus::kConnected));
  EXPECT_EQ(hwc.hotplug_events[1],
            std::make_pair(DisplayHandle{1},
                           DrmHwc::DisplayStatus::kConnected));
  EXPECT_EQ(hwc.hotplug_events[2],
            std::make_pair(DisplayHandle{1},
                           DrmHwc::DisplayStatus::kLinkTrainingFailed));

  EXPECT_TRUE(hwc.UnbindDisplay(external_pipe));
  EXPECT_TRUE(hwc.UnbindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();
}

TEST_F(DrmHwcTest,
       HotplugEventQueuePreservesDisconnectBeforeReconnectOnSameHandle) {
  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  ASSERT_NE(primary_pipe, nullptr);
  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();
  hwc.FlushHotplugEvents();
  hwc.hotplug_events.clear();

  // Queue kDisconnected followed by kConnected for the same handle before
  // FlushHotplugEvents() runs. Both transitions must be delivered in order.
  hwc.ScheduleHotplugEvent(kPrimaryDisplay,
                           DrmHwc::DisplayStatus::kDisconnected);
  hwc.ScheduleHotplugEvent(kPrimaryDisplay, DrmHwc::DisplayStatus::kConnected);
  hwc.FlushHotplugEvents();

  ASSERT_EQ(hwc.hotplug_events.size(), 2U);
  EXPECT_EQ(hwc.hotplug_events[0],
            std::make_pair(DisplayHandle{kPrimaryDisplay},
                           DrmHwc::DisplayStatus::kDisconnected));
  EXPECT_EQ(hwc.hotplug_events[1],
            std::make_pair(DisplayHandle{kPrimaryDisplay},
                           DrmHwc::DisplayStatus::kConnected));

  EXPECT_TRUE(hwc.UnbindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();
}

TEST_F(DrmHwcTest,
       HotplugEventQueueDoesNotInvertConnectBeforeDisconnectOnSameHandle) {
  auto external_pipe = CreatePipeline(/*is_external=*/true);
  ASSERT_NE(external_pipe, nullptr);
  EXPECT_TRUE(hwc.BindDisplay(external_pipe));
  hwc.FinalizeDisplayBinding();
  hwc.FlushHotplugEvents();
  hwc.hotplug_events.clear();

  // Queue kConnected followed by kDisconnected for the same handle before
  // FlushHotplugEvents() runs. The stale kConnected entry must be dropped so
  // FlushHotplugEvents() does not sort kDisconnected ahead of kConnected and
  // report a phantom reconnect for a disconnected display.
  hwc.ScheduleHotplugEvent(kPrimaryDisplay, DrmHwc::DisplayStatus::kConnected);
  hwc.ScheduleHotplugEvent(kPrimaryDisplay,
                           DrmHwc::DisplayStatus::kDisconnected);
  hwc.FlushHotplugEvents();

  ASSERT_EQ(hwc.hotplug_events.size(), 1U);
  EXPECT_EQ(hwc.hotplug_events[0],
            std::make_pair(DisplayHandle{kPrimaryDisplay},
                           DrmHwc::DisplayStatus::kDisconnected));

  EXPECT_TRUE(hwc.UnbindDisplay(external_pipe));
  hwc.FinalizeDisplayBinding();
}

TEST_F(DrmHwcTest, DelayedEdidRecoveryFlushesHotplugEventsToClient) {
  const ScopedTestProperty recovery_delay("vendor.hwc.delayed_edid_recovery_ms",
                                          "10");
  auto shared_dev = std::make_unique<FakeDrmDevice>(&hwc.GetResMan());
  auto* shared_dev_ptr = shared_dev.get();
  shared_dev->AddPipelineResources(/*is_external=*/false);
  auto* ext_conn = shared_dev->AddPipelineResources(/*is_external=*/true);

  // Configure the external connector with a valid 128-byte EDID v1.3 block
  // whose manufacturer ID is "NVT" (0x3A, 0xD4), which matches
  // HasDelayedEdidQuirk().
  constexpr size_t kEdidSize = 128;
  constexpr size_t kEdidHeaderSize = 8;
  constexpr size_t kEdidMfgByte0Index = 8;
  constexpr size_t kEdidMfgByte1Index = 9;
  constexpr size_t kEdidVersionIndex = 18;
  constexpr size_t kEdidRevisionIndex = 19;
  constexpr size_t kEdidChecksumIndex = 127;
  constexpr uint8_t kNvtMfgByte0 = 0x3A;
  constexpr uint8_t kNvtMfgByte1 = 0xD4;
  constexpr uint8_t kEdidVersion1 = 1;
  constexpr uint8_t kEdidRevision3 = 3;
  std::vector<uint8_t> nvt_edid(kEdidSize, 0);
  constexpr uint8_t kEdidHeader[kEdidHeaderSize] = {0x00, 0xFF, 0xFF, 0xFF,
                                                    0xFF, 0xFF, 0xFF, 0x00};
  std::memcpy(nvt_edid.data(), kEdidHeader, sizeof(kEdidHeader));
  nvt_edid[kEdidMfgByte0Index] = kNvtMfgByte0;
  nvt_edid[kEdidMfgByte1Index] = kNvtMfgByte1;
  nvt_edid[kEdidVersionIndex] = kEdidVersion1;
  nvt_edid[kEdidRevisionIndex] = kEdidRevision3;
  uint8_t sum = 0;
  for (size_t i = 0; i < kEdidChecksumIndex; ++i) {
    sum = static_cast<uint8_t>(sum + nvt_edid[i]);
  }
  nvt_edid[kEdidChecksumIndex] = static_cast<uint8_t>(0U - sum);
  ext_conn->SetEdidBlobData(std::move(nvt_edid));

  AddDeviceToResMan(std::move(shared_dev));
  RunUpdateFrontendDisplays();
  // Clear FakeAtomicCommitSink history so its stored AtomicCommitArgs copies do
  // not hold a shared_ptr reference to BindingOwner<DrmPlane> across unbind.
  shared_dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  hwc.FlushHotplugEvents();
  ASSERT_EQ(hwc.hotplug_events.size(), 2U);
  hwc.hotplug_events.clear();

  TriggerDelayedEdidRecovery();
  WaitDelayedEdidRecovery();

  // MaybeScheduleDelayedEdidRecovery() must flush the queued kDisconnected and
  // kConnected events to the HWC client on its own when the recovery thread
  // finishes rebinding the display.
  EXPECT_EQ(hwc.hotplug_events.size(), 2U);
  if (hwc.hotplug_events.size() >= 2U) {
    EXPECT_EQ(hwc.hotplug_events[0].second,
              DrmHwc::DisplayStatus::kDisconnected);
    EXPECT_EQ(hwc.hotplug_events[1].second, DrmHwc::DisplayStatus::kConnected);
  }

  shared_dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  ResetResManDevices();
}

namespace {

std::string MakeUEventPacket(std::initializer_list<std::string_view> fields) {
  std::string packet;
  for (const auto field : fields) {
    packet.append(field.data(), field.size());
    packet.push_back('\0');
  }
  return packet;
}

class BackendHotplugTestBackend : public GenericBackend {
 public:
  explicit BackendHotplugTestBackend(DrmDevice& drm) : GenericBackend(drm) {
  }

  bool UseBackendHotplug() const override {
    return true;
  }

  void SetHotplugHandler(HotplugHandler handler) override {
    hotplug_handler_ = std::move(handler);
  }

  void TriggerHotplug(uint32_t connector_id, bool connected) {
    if (hotplug_handler_) {
      hotplug_handler_(connector_id, connected);
    }
  }

 private:
  HotplugHandler hotplug_handler_;
};

}  // namespace

TEST_F(DrmHwcTest,
       BackendHotplugDisconnectDetachesDisplayEvenBeforeKernelStatusUpdates) {
  const ScopedTestProperty device_prop("vendor.hwc.drm.device",
                                       "/nonexistent_drm_device");

  auto shared_dev = std::make_unique<FakeDrmDevice>(&hwc.GetResMan());
  auto backend = std::make_unique<BackendHotplugTestBackend>(*shared_dev);
  auto* backend_ptr = backend.get();
  shared_dev->SetBackend(std::move(backend));

  shared_dev->AddPipelineResources(/*is_external=*/false);
  shared_dev->AddPipelineResources(/*is_external=*/true);
  DrmConnector* primary_conn = shared_dev->GetConnectors()[0].get();
  DrmConnector* ext_conn = shared_dev->GetConnectors()[1].get();
  const uint32_t primary_id = primary_conn->GetId();
  const uint32_t ext_id = ext_conn->GetId();

  AddDeviceToResMan(std::move(shared_dev));
  InitResManForTest();

  backend_ptr->TriggerHotplug(primary_id, /*connected=*/true);
  backend_ptr->TriggerHotplug(ext_id, /*connected=*/true);
  ASSERT_EQ(GetAttachedPipelineCount(primary_conn), 1U);
  ASSERT_EQ(GetAttachedPipelineCount(ext_conn), 1U);
  hwc.hotplug_events.clear();

  // Backend reports connected = false for ext_id while ext_conn->IsConnected()
  // in DRM has not yet flipped to false. ResourceManager's backend hotplug
  // handler must honor connected == false and detach ext_conn.
  backend_ptr->TriggerHotplug(ext_id, /*connected=*/false);

  EXPECT_EQ(GetAttachedPipelineCount(ext_conn), 0U);
  ASSERT_EQ(hwc.hotplug_events.size(), 1U);
  EXPECT_EQ(hwc.hotplug_events[0],
            std::make_pair(DisplayHandle{1},
                           DrmHwc::DisplayStatus::kDisconnected));

  DeInitResManForTest();
}

TEST_F(DrmHwcTest,
       UEventReadNextConvertsTrailingNullByteAndSupportsLargePackets) {
  int fds[2] = {-1, -1};
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, fds), 0);
  auto uevent = UEvent::CreateInstanceWithFd(MakeUniqueFd(fds[0]));
  UniqueFd write_fd = MakeUniqueFd(fds[1]);
  ASSERT_NE(uevent, nullptr);

  // 1. Standard kernel uevent packet ends with a trailing '\0' byte.
  const std::string short_packet = MakeUEventPacket({
      "change@/devices/pci0000:00/drm/card0",
      "ACTION=change",
      "DEVTYPE=drm_minor",
      "HOTPLUG=1",
      "CONNECTOR=120",
  });
  ASSERT_EQ(write(*write_fd, short_packet.data(), short_packet.size()),
            static_cast<ssize_t>(short_packet.size()));

  auto parsed_short = uevent->ReadNext();
  ASSERT_TRUE(parsed_short.has_value());
  if (!parsed_short) {
    return;
  }
  EXPECT_EQ(parsed_short->find('\0'), std::string::npos)
      << "UEvent::ReadNext() left an un-converted trailing NUL byte in string";

  // 2. Large kernel uevent packet (> 1024 bytes, e.g. long PCIe/USB4 DEVPATH)
  // with HOTPLUG=1 near the end of the packet.
  constexpr size_t kLongDevpathPaddingLen = 1100;
  constexpr size_t kLegacyBufferLimit = 1024U;
  const std::string large_header = "change@" +
                                   std::string(kLongDevpathPaddingLen, 'a');
  const std::string large_packet = MakeUEventPacket({
      large_header,
      "ACTION=change",
      "DEVTYPE=drm_minor",
      "HOTPLUG=1",
  });
  ASSERT_GT(large_packet.size(), kLegacyBufferLimit);
  ASSERT_EQ(write(*write_fd, large_packet.data(), large_packet.size()),
            static_cast<ssize_t>(large_packet.size()));

  auto parsed_large = uevent->ReadNext();
  ASSERT_TRUE(parsed_large.has_value());
  if (!parsed_large) {
    return;
  }
  EXPECT_NE(parsed_large->find("HOTPLUG=1"), std::string::npos)
      << "UEvent::ReadNext() truncated a >1024-byte netlink uevent packet";
}

TEST_F(DrmHwcTest, UEventListenerDoesNotSwallowRapidUnplugReplugWithin200ms) {
  int fds[2] = {-1, -1};
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, fds), 0);
  auto uevent = UEvent::CreateInstanceWithFd(MakeUniqueFd(fds[0]));
  UniqueFd write_fd = MakeUniqueFd(fds[1]);
  ASSERT_NE(uevent, nullptr);

  std::atomic<bool> connector_connected{true};
  std::atomic<int> observed_disconnects{0};
  std::atomic<int> observed_connects{0};

  auto listener = UEventListener::CreateInstance(
      [&]() {
        if (connector_connected.load()) {
          ++observed_connects;
        } else {
          ++observed_disconnects;
        }
      },
      std::move(uevent));
  ASSERT_NE(listener, nullptr);

  constexpr int kRapidHotplugGapMs = 50;
  const std::string hotplug_uevent = MakeUEventPacket({
      "change@/devices/drm/card0",
      "DEVTYPE=drm_minor",
      "HOTPLUG=1",
  });

  // Unplug at t = 0ms, then replug 50ms later (< 200ms).
  connector_connected.store(false);
  ASSERT_EQ(write(*write_fd, hotplug_uevent.data(), hotplug_uevent.size()),
            static_cast<ssize_t>(hotplug_uevent.size()));

  std::this_thread::sleep_for(std::chrono::milliseconds(kRapidHotplugGapMs));

  connector_connected.store(true);
  ASSERT_EQ(write(*write_fd, hotplug_uevent.data(), hotplug_uevent.size()),
            static_cast<ssize_t>(hotplug_uevent.size()));

  std::this_thread::sleep_for(std::chrono::milliseconds(kRapidHotplugGapMs));
  listener.reset();

  EXPECT_GE(observed_disconnects.load(), 1)
      << "UEventListener 200ms sleep swallowed the sub-200ms unplug state";
  EXPECT_GE(observed_connects.load(), 1);
}

TEST_F(DrmHwcTest,
       UEventListenerRunsSettleRetryOnlyWhenHandlerReportsUnsettledConnector) {
  int fds[2] = {-1, -1};
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, fds), 0);
  auto uevent = UEvent::CreateInstanceWithFd(MakeUniqueFd(fds[0]));
  UniqueFd write_fd = MakeUniqueFd(fds[1]);
  ASSERT_NE(uevent, nullptr);

  std::atomic<bool> report_unsettled{false};
  std::atomic<int> handler_calls{0};
  auto listener = UEventListener::CreateInstance(
      [&]() -> bool {
        ++handler_calls;
        return report_unsettled.exchange(false);
      },
      std::move(uevent));
  ASSERT_NE(listener, nullptr);

  constexpr int kPostSettleWaitMs = 250;
  const std::string hotplug_uevent = MakeUEventPacket({
      "change@/devices/drm/card0",
      "DEVTYPE=drm_minor",
      "HOTPLUG=1",
  });

  // 1. When all connectors are settled (handler returns false), no 200ms
  // settle retry should run.
  ASSERT_EQ(write(*write_fd, hotplug_uevent.data(), hotplug_uevent.size()),
            static_cast<ssize_t>(hotplug_uevent.size()));
  std::this_thread::sleep_for(std::chrono::milliseconds(kPostSettleWaitMs));
  EXPECT_EQ(handler_calls.load(), 1);

  // 2. When a connector is still unsettled (handler returns true on first
  // pass), UEventListener must run the post-200ms settle retry.
  handler_calls.store(0);
  report_unsettled.store(true);
  ASSERT_EQ(write(*write_fd, hotplug_uevent.data(), hotplug_uevent.size()),
            static_cast<ssize_t>(hotplug_uevent.size()));
  std::this_thread::sleep_for(std::chrono::milliseconds(kPostSettleWaitMs));
  listener.reset();
  EXPECT_EQ(handler_calls.load(), 2);
}

TEST_F(DrmHwcTest,
       RefreshConnectorsAddsNewDynamicConnectorsAndReturnsStaleConnectors) {
  constexpr uint32_t kMstConnId1 = 200;
  constexpr uint32_t kMstConnId2 = 201;
  fake_device->AddPipelineResources(/*is_external=*/false);
  fake_device->AddPipelineResources(/*is_external=*/true);
  const uint32_t static_id_0 = fake_device->GetConnectors()[0]->GetId();
  const uint32_t static_id_1 = fake_device->GetConnectors()[1]->GetId();

  // Dynamic MST connectors 200 and 201 appear in DRM resources.
  fake_device->SetResourceConnectorIds(
      {static_id_0, static_id_1, kMstConnId1, kMstConnId2});
  {
    auto stale = fake_device->RefreshConnectors();
    EXPECT_TRUE(stale.empty());
  }
  ASSERT_EQ(fake_device->GetConnectors().size(), 4U);
  EXPECT_EQ(fake_device->GetConnectors()[2]->GetId(), kMstConnId1);
  EXPECT_EQ(fake_device->GetConnectors()[3]->GetId(), kMstConnId2);

  // Now MST connector 200 is unplugged and removed from DRM resources while 201
  // remains present.
  fake_device->SetResourceConnectorIds({static_id_0, static_id_1, kMstConnId2});
  {
    auto stale = fake_device->RefreshConnectors();
    ASSERT_EQ(stale.size(), 1U);
    EXPECT_EQ(stale[0]->GetId(), kMstConnId1);
  }
  ASSERT_EQ(fake_device->GetConnectors().size(), 3U);
  EXPECT_EQ(fake_device->GetConnectors()[2]->GetId(), kMstConnId2);
}

TEST_F(DrmHwcTest,
       NotifyDisplayLinkStatusRefreshesPrunedConfigsAndRemapsActiveConfig) {
  constexpr uint16_t kUhdWidth = 3840;
  constexpr uint16_t kUhdHeight = 2160;
  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  auto* ext_conn = fake_device->AddPipelineResourcesWithModes(
      {CreateFakeDrmMode(kUhdWidth, kUhdHeight, kFakeDefaultModeVRefresh,
                         DRM_MODE_TYPE_PREFERRED, "2160p60"),
       CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kFakeDefaultModeVRefresh, 0, "1080p60")},
      /*is_external=*/true);
  std::shared_ptr<DrmDisplayPipeline> external_pipe = CreatePipeline(*ext_conn);
  ASSERT_NE(primary_pipe, nullptr);
  ASSERT_NE(external_pipe, nullptr);
  ASSERT_NE(ext_conn, nullptr);

  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  EXPECT_TRUE(hwc.BindDisplay(external_pipe));
  hwc.FinalizeDisplayBinding();
  hwc.FlushHotplugEvents();

  {
    auto get_display_result = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_display_result);

    HwcDisplay& ext_display = get_display_result->Get();
    EXPECT_EQ(ext_display.SetPowerMode(HwcDisplay::PowerMode::kOn),
              HwcDisplay::Error::kNone);

    const auto initial_configs = ext_display.GetDisplayConfigs();
    ASSERT_EQ(initial_configs.size(), 2U);
    ASSERT_NE(ext_display.GetCurrentConfig(), nullptr);
    ASSERT_NE(ext_display.GetLastRequestedConfig(), nullptr);
    EXPECT_EQ(ext_display.GetLastRequestedConfig()->mode.GetRawMode().hdisplay,
              kUhdWidth);
  }

  // Simulate kernel link-status = BAD pruning the 4K mode so only 1080p60
  // remains on the connector.
  ext_conn->SetModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kFakeDefaultModeVRefresh, DRM_MODE_TYPE_PREFERRED,
                         "1080p60")});

  hwc.hotplug_events.clear();
  fake_device->GetFakeAtomicCommitSink()->ClearHistory();

  hwc.NotifyDisplayLinkStatus(external_pipe);
  hwc.FlushHotplugEvents();

  {
    auto get_display_result = hwc.GetConstDisplay(1);
    ASSERT_TRUE(get_display_result);
    const HwcDisplay& ext_display = get_display_result->Get();
    const auto refreshed_configs = ext_display.GetDisplayConfigs();
    EXPECT_EQ(refreshed_configs.size(), 1U)
        << "NotifyDisplayLinkStatus() did not refresh HwcDisplay::configs_ "
           "from the connector's pruned mode list";
    EXPECT_EQ(ext_display.GetCurrentConfig(), nullptr)
        << "GetCurrentConfig() must be invalidated until SetConfig() commits "
           "the pruned mode";
    ASSERT_NE(ext_display.GetLastRequestedConfig(), nullptr)
        << "GetLastRequestedConfig() returned nullptr after link-status config "
           "refresh";
    if (refreshed_configs.size() == 1U) {
      EXPECT_EQ(ext_display.GetLastRequestedConfig()->id,
                refreshed_configs[0].id);
      EXPECT_EQ(ext_display.GetLastRequestedConfig()
                    ->mode.GetRawMode()
                    .hdisplay,
                kFakeDefaultModeWidth);
    }
  }
  EXPECT_EQ(fake_device->GetFakeAtomicCommitSink()->GetExecuteCommitCount(), 0U)
      << "NotifyDisplayLinkStatus() must not perform an autonomous KMS modeset";
  ASSERT_EQ(hwc.hotplug_events.size(), 1U);
  EXPECT_EQ(hwc.hotplug_events[0],
            std::make_pair(DisplayHandle{1},
                           DrmHwc::DisplayStatus::kLinkTrainingFailed));

  EXPECT_TRUE(hwc.UnbindDisplay(external_pipe));
  EXPECT_TRUE(hwc.UnbindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();
}

TEST_F(DrmHwcTest,
       NotifyDisplayLinkStatusEmitsIncompatibleCableWhenAllModesPruned) {
  auto shared_dev = std::make_unique<FakeDrmDevice>(&hwc.GetResMan());
  auto* shared_dev_ptr = shared_dev.get();
  shared_dev->AddPipelineResources(/*is_external=*/false);
  auto* ext_conn = shared_dev->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(ext_conn, nullptr);

  AddDeviceToResMan(std::move(shared_dev));
  RunUpdateFrontendDisplays();
  shared_dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  hwc.FlushHotplugEvents();
  ASSERT_EQ(GetAttachedPipelineCount(ext_conn), 1U);
  ASSERT_TRUE(hwc.GetConstDisplay(1));

  // Simulate terminal link training failure where the kernel prunes all modes
  // on the connector and sets link-status = BAD while the cable remains plugged
  // in.
  ext_conn->SetModes({});
  ext_conn->SetLinkStatusPropertyValue(DRM_MODE_LINK_STATUS_BAD);

  hwc.hotplug_events.clear();
  RunUpdateFrontendDisplays();
  hwc.FlushHotplugEvents();

  EXPECT_EQ(GetAttachedPipelineCount(ext_conn), 1U);
  ASSERT_EQ(hwc.hotplug_events.size(), 1U);
  EXPECT_EQ(hwc.hotplug_events[0],
            std::make_pair(DisplayHandle{1},
                           DrmHwc::DisplayStatus::kIncompatibleCable));

  // A subsequent hotplug sweep while still 0-mode + link-status = BAD must not
  // emit duplicate kIncompatibleCable events.
  hwc.hotplug_events.clear();
  RunUpdateFrontendDisplays();
  hwc.FlushHotplugEvents();
  EXPECT_TRUE(hwc.hotplug_events.empty());

  // Also verify initial plug-in with 0 modes + link-status = BAD emits
  // kIncompatibleCable once without attaching a pipeline.
  hwc.hotplug_events.clear();
  ext_conn->SetConnected(false);
  RunUpdateFrontendDisplays();
  hwc.FlushHotplugEvents();
  hwc.hotplug_events.clear();

  ext_conn->SetConnected(true);
  ext_conn->SetModes({});
  ext_conn->SetLinkStatusPropertyValue(DRM_MODE_LINK_STATUS_BAD);
  RunUpdateFrontendDisplays();
  hwc.FlushHotplugEvents();
  EXPECT_EQ(GetAttachedPipelineCount(ext_conn), 0U);
  ASSERT_EQ(hwc.hotplug_events.size(), 1U);
  EXPECT_EQ(hwc.hotplug_events[0].second,
            DrmHwc::DisplayStatus::kIncompatibleCable);

  shared_dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  ResetResManDevices();
}

TEST_F(DrmHwcTest,
       ResourceManagerInitRefreshesDynamicMstConnectorsBeforeBindingDisplays) {
  const ScopedTestProperty device_prop("vendor.hwc.drm.device",
                                       "/nonexistent_drm_device");
  constexpr uint32_t kDynamicMstConnId = 250;
  constexpr uint32_t kDynamicMstCrtcId = 251;
  constexpr uint32_t kDynamicMstPlaneId = 252;

  auto shared_dev = std::make_unique<FakeDrmDevice>(&hwc.GetResMan());
  shared_dev->GetFakeAtomicCommitSink()->SetDriveStateManager(true);

  // Initial DrmDevice::Init() only captured the internal panel and the 1st MST
  // connector before the kernel's asynchronous MST LINK_ADDRESS worker finished
  // registering the 2nd MST connector (kDynamicMstConnId).
  shared_dev->AddPipelineResources(/*is_external=*/false);
  shared_dev->AddPipelineResources(/*is_external=*/true);
  const uint32_t primary_id = shared_dev->GetConnectors()[0]->GetId();
  const uint32_t first_mst_id = shared_dev->GetConnectors()[1]->GetId();

  // Provide an available encoder/CRTC/plane for the 2nd MST connector and
  // expose kDynamicMstConnId in drmModeGetResources() before
  // ResourceManager::Init() runs UpdateFrontendDisplays().
  shared_dev->AddEncoder(
      std::make_unique<FakeDrmEncoder>(kDynamicMstConnId, kDynamicMstCrtcId));
  shared_dev->AddCrtc(std::make_unique<FakeDrmCrtc>(kDynamicMstCrtcId));
  shared_dev->AddPlane(
      std::make_unique<FakeDrmPlane>(*shared_dev, DRM_PLANE_TYPE_PRIMARY,
                                     /*is_valid=*/true, kDynamicMstPlaneId));
  shared_dev->SetResourceConnectorIds(
      {primary_id, first_mst_id, kDynamicMstConnId});

  auto* shared_dev_ptr = shared_dev.get();
  AddDeviceToResMan(std::move(shared_dev));

  InitResManForTest();

  EXPECT_EQ(shared_dev_ptr->GetConnectors().size(), 3U)
      << "ResourceManager::Init() failed to call RefreshConnectors() before "
         "UpdateFrontendDisplays(), dropping the boot-connected MST connector";
  EXPECT_TRUE(hwc.GetConstDisplay(kPrimaryDisplay));
  EXPECT_TRUE(hwc.GetConstDisplay(1));
  EXPECT_TRUE(hwc.GetConstDisplay(2))
      << "2nd external MST display (kDynamicMstConnId) was not bound during "
         "ResourceManager::Init()";

  shared_dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  DeInitResManForTest();
}

TEST_F(DrmHwcTest,
       UEventListenerTriggersHotplugOnDrmConnectorAddAndRemoveUevents) {
  int fds[2] = {-1, -1};
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, fds), 0);
  auto uevent = UEvent::CreateInstanceWithFd(MakeUniqueFd(fds[0]));
  UniqueFd write_fd = MakeUniqueFd(fds[1]);
  ASSERT_NE(uevent, nullptr);

  std::atomic<int> hotplug_callbacks{0};
  auto listener = UEventListener::CreateInstance([&]() { ++hotplug_callbacks; },
                                                 std::move(uevent));
  ASSERT_NE(listener, nullptr);

  constexpr int kDeliveryWaitMs = 50;
  const std::string connector_add_uevent = MakeUEventPacket({
      "add@/devices/pci0000:00/drm/card0/card0-DP-5",
      "ACTION=add",
      "DEVTYPE=drm_connector",
      "SUBSYSTEM=drm",
  });

  ASSERT_EQ(write(*write_fd, connector_add_uevent.data(),
                  connector_add_uevent.size()),
            static_cast<ssize_t>(connector_add_uevent.size()));
  std::this_thread::sleep_for(std::chrono::milliseconds(kDeliveryWaitMs));
  EXPECT_GE(hotplug_callbacks.load(), 1)
      << "UEventListener ignored DEVTYPE=drm_connector ACTION=add uevent";

  const int after_add = hotplug_callbacks.load();
  const std::string connector_remove_uevent = MakeUEventPacket({
      "remove@/devices/pci0000:00/drm/card0/card0-DP-5",
      "ACTION=remove",
      "DEVTYPE=drm_connector",
      "SUBSYSTEM=drm",
  });

  ASSERT_EQ(write(*write_fd, connector_remove_uevent.data(),
                  connector_remove_uevent.size()),
            static_cast<ssize_t>(connector_remove_uevent.size()));
  std::this_thread::sleep_for(std::chrono::milliseconds(kDeliveryWaitMs));
  listener.reset();

  EXPECT_GT(hotplug_callbacks.load(), after_add)
      << "UEventListener ignored DEVTYPE=drm_connector ACTION=remove uevent";
}

namespace {

class ScopedErrorLogCapture {
 public:
  ScopedErrorLogCapture() {
#ifdef ANDROID
    GetCapturedErrors().clear();
    __android_log_set_logger([](const struct __android_log_message* msg) {
      if (msg != nullptr && msg->priority >= ANDROID_LOG_ERROR &&
          msg->message != nullptr) {
        std::lock_guard<std::mutex> lock(GetMutex());
        GetCapturedErrors() += msg->message;
        GetCapturedErrors() += "\n";
      }
    });
#else
    testing::internal::CaptureStderr();
#endif
  }

  ~ScopedErrorLogCapture() {
    if (!active_) {
      return;
    }
    active_ = false;
#ifdef ANDROID
#ifdef __ANDROID__
    __android_log_set_logger(__android_log_logd_logger);
#else
    __android_log_set_logger(__android_log_stderr_logger);
#endif
#else
    (void)testing::internal::GetCapturedStderr();
#endif
  }

  ScopedErrorLogCapture(const ScopedErrorLogCapture&) = delete;
  ScopedErrorLogCapture& operator=(const ScopedErrorLogCapture&) = delete;
  ScopedErrorLogCapture(ScopedErrorLogCapture&&) = delete;
  ScopedErrorLogCapture& operator=(ScopedErrorLogCapture&&) = delete;

  std::string StopAndGetErrors() {
    if (!active_) {
      return {};
    }
    active_ = false;
#ifdef ANDROID
#ifdef __ANDROID__
    __android_log_set_logger(__android_log_logd_logger);
#else
    __android_log_set_logger(__android_log_stderr_logger);
#endif
    std::lock_guard<std::mutex> lock(GetMutex());
    std::string result = GetCapturedErrors();
    GetCapturedErrors().clear();
    return result;
#else
    return testing::internal::GetCapturedStderr();
#endif
  }

 private:
#ifdef ANDROID
  static std::mutex& GetMutex() {
    static auto* m = new std::mutex();
    return *m;
  }
  static std::string& GetCapturedErrors() {
    static auto* s = new std::string();
    return *s;
  }
#endif
  bool active_ = true;
};

}  // namespace

TEST_F(DrmHwcTest,
       TransientConnectorVanishSuppressesErrorLogsWhileRealIoErrorLogsError) {
  constexpr uint32_t kVanishedMstConnId = 310;
  constexpr uint32_t kMidInitVanishedMstConnId = 311;
  constexpr uint32_t kFaultyConnId = 312;
  constexpr uint32_t kPostCrtcIdVanishedMstConnId = 313;

  // 1. CreateInstance on a connector that vanished (-ENOENT) before
  // drmModeGetConnector() must return nullptr without emitting ALOGE.
  fake_device->SetGetConnectorFailureErrno(kVanishedMstConnId, ENOENT);
  {
    ScopedErrorLogCapture capture;
    auto conn = DrmConnector::CreateInstance(*fake_device, kVanishedMstConnId);
    const std::string errors = capture.StopAndGetErrors();
    EXPECT_EQ(conn, nullptr);
    EXPECT_EQ(errors.find("Failed to get connector"), std::string::npos)
        << "Expected no ALOGE on transient -ENOENT connector vanish, got: "
        << errors;
  }

  // 2. CreateInstance on a connector that existed during drmModeGetConnector()
  // but vanished (-ENODEV) before drmModeObjectGetProperties() in Init() (both
  // before required DPMS/CRTC_ID and during optional property discovery after
  // DPMS/CRTC_ID succeed) must return nullptr without emitting ALOGE.
  fake_device
      ->SetFakeRawConnectorForGetConnector(kMidInitVanishedMstConnId,
                                           /*encoder_id=*/kFirstEncoderId,
                                           DRM_MODE_CONNECTOR_DisplayPort);
  fake_device->SetGetObjectPropertiesFailureErrno(kMidInitVanishedMstConnId,
                                                  ENODEV);
  {
    ScopedErrorLogCapture capture;
    auto conn = DrmConnector::CreateInstance(*fake_device,
                                             kMidInitVanishedMstConnId);
    const std::string errors = capture.StopAndGetErrors();
    EXPECT_EQ(conn, nullptr);
    EXPECT_TRUE(errors.empty())
        << "Expected zero ALOGE logs when connector vanishes mid-Init(), got: "
        << errors;
  }

  fake_device
      ->SetFakeRawConnectorForGetConnector(kPostCrtcIdVanishedMstConnId,
                                           /*encoder_id=*/kFirstEncoderId,
                                           DRM_MODE_CONNECTOR_DisplayPort);
  fake_device->RegisterFakeObjectProperty(kPostCrtcIdVanishedMstConnId, "DPMS",
                                          1);
  fake_device->RegisterFakeObjectProperty(kPostCrtcIdVanishedMstConnId,
                                          "CRTC_ID", 2);
  fake_device->SetGetObjectPropertiesFailureErrno(kPostCrtcIdVanishedMstConnId,
                                                  ENODEV);
  {
    ScopedErrorLogCapture capture;
    auto conn = DrmConnector::CreateInstance(*fake_device,
                                             kPostCrtcIdVanishedMstConnId);
    const std::string errors = capture.StopAndGetErrors();
    EXPECT_EQ(conn, nullptr);
    EXPECT_TRUE(errors.empty())
        << "Expected zero ALOGE logs when connector vanishes during optional "
           "property discovery in Init(), got: "
        << errors;
  }

  // 3. UpdateModesAndProperties() on an existing MST connector that vanished
  // (-ENOENT) must mark the connector deleted and disconnected without ALOGE.
  auto* existing_mst = fake_device->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(existing_mst, nullptr);
  fake_device->SetGetConnectorFailureErrno(existing_mst->GetId(), ENOENT);
  {
    ScopedErrorLogCapture capture;
    const int ret = existing_mst->CallBaseUpdateModesAndProperties();
    const std::string errors = capture.StopAndGetErrors();
    EXPECT_EQ(ret, -ENODEV);
    EXPECT_TRUE(existing_mst->IsDeleted());
    EXPECT_EQ(errors.find("Failed to get connector"), std::string::npos)
        << "Expected no ALOGE on transient -ENOENT UpdateModesAndProperties(), "
           "got: "
        << errors;
  }

  // 4. Genuine hardware/driver I/O error (-EIO) MUST still emit ALOGE.
  fake_device->SetGetConnectorFailureErrno(kFaultyConnId, EIO);
  {
    ScopedErrorLogCapture capture;
    auto conn = DrmConnector::CreateInstance(*fake_device, kFaultyConnId);
    const std::string errors = capture.StopAndGetErrors();
    EXPECT_EQ(conn, nullptr);
    EXPECT_NE(errors.find("Failed to get connector"), std::string::npos)
        << "Expected ALOGE on genuine -EIO connector failure, got: " << errors;
  }
}

TEST_F(DrmHwcTest,
       UEventListenerSkipsDuplicateSettleSweepWhenSettledButRetriesUnsettled) {
  const ScopedTestProperty device_prop("vendor.hwc.drm.device",
                                       "/nonexistent_drm_device");
  auto shared_dev = std::make_unique<FakeDrmDevice>(&hwc.GetResMan());
  shared_dev->GetFakeAtomicCommitSink()->SetDriveStateManager(true);
  auto* internal_conn = shared_dev->AddPipelineResources(/*is_external=*/false);
  auto* ext_conn = shared_dev->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(internal_conn, nullptr);
  ASSERT_NE(ext_conn, nullptr);
  ext_conn->SetConnected(false);
  shared_dev->SetResourceConnectorIds(
      {internal_conn->GetId(), ext_conn->GetId()});

  std::atomic<size_t> refresh_calls{0};
  shared_dev->SetGetResourcesHook([&]() { ++refresh_calls; });

  auto* shared_dev_ptr = shared_dev.get();
  AddDeviceToResMan(std::move(shared_dev));
  InitResManForTest();

  int fds[2] = {-1, -1};
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, fds), 0);
  auto uevent = UEvent::CreateInstanceWithFd(MakeUniqueFd(fds[0]));
  UniqueFd write_fd = MakeUniqueFd(fds[1]);
  ASSERT_NE(uevent, nullptr);
  StartUEventListenerForTest(std::move(uevent));

  constexpr int kPostSettleWaitMs = 280;
  const std::string hotplug_uevent = MakeUEventPacket(
      {"change@/devices/drm/card0", "DEVTYPE=drm_minor", "HOTPLUG=1"});

  // 1. Cleanly settled hotplug connect: ext_conn already has valid modes on the
  // initial uevent sweep, so no duplicate 200ms trailing settle sweep should
  // execute after the quiet timeout expires.
  {
    std::scoped_lock lock(hwc.GetResMan().GetMainLock());
    ext_conn->SetConnected(true);
    ext_conn->SetModes({CreateFakeDrmMode()});
  }
  refresh_calls.store(0);
  internal_conn->ResetUpdateModesCallCount();

  ASSERT_EQ(write(*write_fd, hotplug_uevent.data(), hotplug_uevent.size()),
            static_cast<ssize_t>(hotplug_uevent.size()));
  std::this_thread::sleep_for(std::chrono::milliseconds(kPostSettleWaitMs));

  EXPECT_EQ(GetAttachedPipelineCount(ext_conn), 1U);
  EXPECT_EQ(refresh_calls.load(), 1U)
      << "Cleanly settled hotplug ran a duplicate 200ms trailing settle sweep";
  EXPECT_EQ(internal_conn->GetUpdateModesCallCount(), 1U)
      << "Cleanly settled hotplug re-probed connector modes a second time";

  // Reset ext_conn to disconnected for Subtest 2.
  {
    std::scoped_lock lock(hwc.GetResMan().GetMainLock());
    ext_conn->SetConnected(false);
  }
  ASSERT_EQ(write(*write_fd, hotplug_uevent.data(), hotplug_uevent.size()),
            static_cast<ssize_t>(hotplug_uevent.size()));
  std::this_thread::sleep_for(std::chrono::milliseconds(kPostSettleWaitMs));
  ASSERT_EQ(GetAttachedPipelineCount(ext_conn), 0U);
  shared_dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();

  // 2. Unsettled initial HPD pulse (0 modes on first probe, valid modes ready
  // before the 200ms settle timeout with NO follow-up uevent): UEventListener
  // MUST execute the 200ms trailing settle retry and bind the display.
  constexpr int kInitialSweepAllowanceMs = 50;
  {
    std::scoped_lock lock(hwc.GetResMan().GetMainLock());
    ext_conn->SetConnected(true);
    ext_conn->SetModes({});
  }
  refresh_calls.store(0);
  ext_conn->ResetUpdateModesCallCount();

  ASSERT_EQ(write(*write_fd, hotplug_uevent.data(), hotplug_uevent.size()),
            static_cast<ssize_t>(hotplug_uevent.size()));
  std::this_thread::sleep_for(
      std::chrono::milliseconds(kInitialSweepAllowanceMs));
  EXPECT_EQ(GetAttachedPipelineCount(ext_conn), 0U);
  EXPECT_EQ(refresh_calls.load(), 1U);

  {
    std::scoped_lock lock(hwc.GetResMan().GetMainLock());
    ext_conn->SetModes({CreateFakeDrmMode()});
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(kPostSettleWaitMs));

  EXPECT_EQ(GetAttachedPipelineCount(ext_conn), 1U)
      << "Unsettled 0-mode initial HPD pulse was not recovered by 200ms settle "
         "retry";
  EXPECT_EQ(refresh_calls.load(), 2U)
      << "Expected initial sweep + one 200ms settle retry for unsettled "
         "0-mode connector";

  shared_dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  DeInitResManForTest();
}

TEST_F(DrmHwcTest,
       HotplugProbesConnectorsOutsideMainLockAndScopesByUeventConnectorId) {
  const ScopedTestProperty device_prop("vendor.hwc.drm.device",
                                       "/nonexistent_drm_device");
  auto shared_dev = std::make_unique<FakeDrmDevice>(&hwc.GetResMan());
  shared_dev->GetFakeAtomicCommitSink()->SetDriveStateManager(true);
  auto* internal_conn = shared_dev->AddPipelineResources(/*is_external=*/false);
  auto* ext_conn = shared_dev->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(internal_conn, nullptr);
  ASSERT_NE(ext_conn, nullptr);
  ext_conn->SetConnected(false);
  shared_dev->SetResourceConnectorIds(
      {internal_conn->GetId(), ext_conn->GetId()});

  auto* shared_dev_ptr = shared_dev.get();
  AddDeviceToResMan(std::move(shared_dev));
  InitResManForTest();

  int fds[2] = {-1, -1};
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, fds), 0);
  auto uevent = UEvent::CreateInstanceWithFd(MakeUniqueFd(fds[0]));
  UniqueFd write_fd = MakeUniqueFd(fds[1]);
  ASSERT_NE(uevent, nullptr);
  StartUEventListenerForTest(std::move(uevent));

  auto is_main_lock_free_from_other_thread = [this]() {
    bool unlocked = false;
    std::thread probe_thread([this, &unlocked]() {
      if (hwc.GetResMan().GetMainLock().try_lock()) {
        hwc.GetResMan().GetMainLock().unlock();
        unlocked = true;
      }
    });
    probe_thread.join();
    return unlocked;
  };

  std::atomic<bool> resources_probed_unlocked{false};
  std::atomic<bool> modes_probed_unlocked{false};
  shared_dev_ptr->SetGetResourcesHook([&]() {
    resources_probed_unlocked.store(is_main_lock_free_from_other_thread());
  });
  ext_conn->SetUpdateModesHook([&]() {
    modes_probed_unlocked.store(is_main_lock_free_from_other_thread());
  });

  internal_conn->ResetUpdateModesCallCount();
  ext_conn->ResetUpdateModesCallCount();
  {
    std::scoped_lock lock(hwc.GetResMan().GetMainLock());
    ext_conn->SetConnected(true);
    ext_conn->SetModes({CreateFakeDrmMode()});
  }

  constexpr int kDeliveryWaitMs = 80;
  const std::string scoped_hotplug = MakeUEventPacket(
      {"change@/devices/drm/card0", "DEVTYPE=drm_minor", "HOTPLUG=1",
       "CONNECTOR=" + std::to_string(ext_conn->GetId())});

  ASSERT_EQ(write(*write_fd, scoped_hotplug.data(), scoped_hotplug.size()),
            static_cast<ssize_t>(scoped_hotplug.size()));
  std::this_thread::sleep_for(std::chrono::milliseconds(kDeliveryWaitMs));

  shared_dev_ptr->SetGetResourcesHook(nullptr);
  ext_conn->SetUpdateModesHook(nullptr);

  EXPECT_EQ(GetAttachedPipelineCount(ext_conn), 1U);
  EXPECT_TRUE(resources_probed_unlocked.load())
      << "drmModeGetResources() was called while holding GetMainLock()";
  EXPECT_TRUE(modes_probed_unlocked.load())
      << "UpdateModesAndProperties() was called while holding GetMainLock()";
  EXPECT_EQ(internal_conn->GetUpdateModesCallCount(), 0U)
      << "Settled internal connector was re-probed despite CONNECTOR="
      << ext_conn->GetId() << " scoping";
  EXPECT_GE(ext_conn->GetUpdateModesCallCount(), 1U);

  shared_dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  DeInitResManForTest();
}

TEST_F(DrmHwcTest, OffLockHotplugProbeDoesNotOverwriteFresherMainLockReprobe) {
  auto shared_dev = std::make_unique<FakeDrmDevice>(&hwc.GetResMan());
  auto* shared_dev_ptr = shared_dev.get();

  constexpr uint32_t kExtEncoderId = 81;
  constexpr uint32_t kExtCrtcId = 82;
  constexpr uint32_t kExtConnectorId = 83;
  constexpr uint32_t kExtPlaneId = 183;

  auto enc = std::make_unique<FakeDrmEncoder>(kExtEncoderId, kExtCrtcId);
  enc->InitRawEncoder(kFakeAllCrtcsMask);
  shared_dev->AddEncoder(std::move(enc));
  shared_dev->AddCrtc(std::make_unique<FakeDrmCrtc>(kExtCrtcId));
  shared_dev->AddPlane(
      std::make_unique<FakeDrmPlane>(*shared_dev, DRM_PLANE_TYPE_PRIMARY,
                                     /*is_valid=*/true, kExtPlaneId));

  shared_dev->RegisterFakeObjectProperty(kExtConnectorId, "DPMS", 1);
  shared_dev->RegisterFakeObjectProperty(kExtConnectorId, "CRTC_ID", 2);
  shared_dev
      ->SetFakeRawConnectorForGetConnector(kExtConnectorId, kExtEncoderId,
                                           DRM_MODE_CONNECTOR_DisplayPort);
  auto real_conn = DrmConnector::CreateInstance(*shared_dev, kExtConnectorId);
  ASSERT_NE(real_conn, nullptr);
  auto* real_conn_ptr = real_conn.get();
  shared_dev->AddConnector(std::move(real_conn));
  shared_dev->SetResourceConnectorIds({kExtConnectorId});

  AddDeviceToResMan(std::move(shared_dev));

  // Initially Phase 2 off-lock probe sees a vanished/disconnected connector
  // (ENOENT), but while Phase 2 is in flight outside GetMainLock(), a
  // synchronous caller under GetMainLock() (e.g. SetPowerMode(kOn)) re-probes
  // the connector after it comes back online. Phase 3 must not overwrite that
  // fresher state with the stale Phase-2 ENOENT result.
  shared_dev_ptr->SetGetConnectorFailureErrno(kExtConnectorId, ENOENT);
  std::atomic<bool> hook_ran{false};
  shared_dev_ptr->SetGetConnectorHook([&](uint32_t id) {
    if (id != kExtConnectorId || hook_ran.exchange(true)) {
      return;
    }
    std::thread main_lock_prober([&]() {
      std::scoped_lock lock(hwc.GetResMan().GetMainLock());
      shared_dev_ptr->SetGetConnectorFailureErrno(kExtConnectorId,
                                                  std::nullopt);
      EXPECT_EQ(real_conn_ptr->UpdateModesAndProperties(), 0);
    });
    main_lock_prober.join();
  });

  UEventListener::HotplugEvent event{};
  event.connector_ids.insert(kExtConnectorId);
  InvokeHandleUEventHotplugForTest(event);

  shared_dev_ptr->SetGetConnectorHook(nullptr);
  EXPECT_TRUE(hook_ran.load());
  EXPECT_FALSE(real_conn_ptr->IsDeleted())
      << "Stale Phase-2 off-lock probe overwrote fresher synchronous "
         "UpdateModesAndProperties() state";
  EXPECT_TRUE(real_conn_ptr->IsConnected());

  shared_dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  DeInitResManForTest();
}

TEST_F(DrmHwcTest,
       EarlyBootAnimationCommitsPureSeamlessPageflipWithoutPowerMode) {
  TemporaryFile tf;
  WriteValidRawAnimationFile(tf.fd, /*num_frames=*/2);

  const ScopedTestProperty enable_prop("vendor.hwc.drm.bootanim.enable", "1");
  const ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");
  const ScopedTestProperty hold_prop("vendor.hwc.drm.early_boot_hold_ms", "0");
  const ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);

  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  ASSERT_NE(primary_pipe, nullptr);

  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  auto* sink = fake_device->GetFakeAtomicCommitSink();
  sink->ClearHistory();

  hwc.StartEarlyBootAnimation();
  hwc.WaitForCompletionAndStopEarlyBootAnimation();

  const auto& history = sink->GetCommitHistory();
  ASSERT_GE(history.size(), 2U);
  for (size_t i = 0; i < history.size(); ++i) {
    ASSERT_FALSE(history[i].empty());
    const auto& frame_args = history[i].front();
    EXPECT_TRUE(frame_args.seamless) << "Frame " << i << " was not seamless";
    EXPECT_FALSE(frame_args.display_mode.has_value())
        << "Frame " << i << " unexpectedly carried display_mode";
    EXPECT_FALSE(frame_args.power_mode.has_value())
        << "Frame " << i
        << " carried redundant power_mode, triggering spurious config-result "
           "telemetry and blocking nonblock flag evaluation";
  }

  sink->ClearHistory();
}

TEST_F(DrmHwcTest, DrmConnectorInitPopulatesInitialModesWithoutSecondProbe) {
  constexpr uint32_t kInitModesConnId = 320;
  fake_device->RegisterFakeObjectProperty(kInitModesConnId, "DPMS",
                                          kFakeDpmsPropId, DRM_MODE_PROP_ENUM,
                                          DRM_MODE_DPMS_ON);
  fake_device->RegisterFakeObjectProperty(kInitModesConnId, "CRTC_ID",
                                          kFakeConnectorCrtcPropId,
                                          DRM_MODE_PROP_OBJECT, 0);
  fake_device
      ->SetFakeRawConnectorForGetConnector(kInitModesConnId,
                                           /*encoder_id=*/kFirstEncoderId,
                                           DRM_MODE_CONNECTOR_eDP,
                                           {CreateFakeDrmMode().GetRawMode()});
  size_t get_connector_calls = 0;
  fake_device->SetGetConnectorHook([&](uint32_t conn_id) {
    if (conn_id == kInitModesConnId) {
      ++get_connector_calls;
    }
  });

  auto init_conn = DrmConnector::CreateInstance(*fake_device, kInitModesConnId);
  ASSERT_NE(init_conn, nullptr);
  EXPECT_EQ(get_connector_calls, 1U);
  EXPECT_EQ(init_conn->GetModes().size(), 1U)
      << "DrmConnector::Init() discarded modes already fetched by "
         "CreateInstance(), forcing a redundant startup drmModeGetConnector() "
         "probe";
}

namespace {

std::string MakeHotplugUeventPacket() {
  constexpr size_t kCardHeaderLen = 26;
  constexpr size_t kDevtypeLen = 18;
  constexpr size_t kHotplugLen = 10;
  return std::string("change@/devices/drm/card0\0", kCardHeaderLen) +
         std::string("DEVTYPE=drm_minor\0", kDevtypeLen) +
         std::string("HOTPLUG=1\0", kHotplugLen);
}

struct DeferredHotplugTestEnv {
  TemporaryFile tf;
  ScopedTestProperty device_prop{"vendor.hwc.drm.device",
                                 "/nonexistent_drm_device"};
  ScopedTestProperty enable_prop{"vendor.hwc.drm.bootanim.enable", "1"};
  ScopedTestProperty completed_prop{"vendor.hwc.bootanim.completed", "0"};
  ScopedTestProperty hold_prop{"vendor.hwc.drm.early_boot_hold_ms", "250"};
  ScopedTestProperty path_prop;
  FakeDrmDevice* shared_dev_ptr = nullptr;
  FakeDrmConnector* ext_conn = nullptr;
  UniqueFd write_fd = MakeUniqueFd(-1);

  explicit DeferredHotplugTestEnv(DrmHwcTest& fixture)
      : path_prop("ro.vendor.hwc.bootanim.path", tf.path) {
    DrmHwcTest::WriteValidRawAnimationFile(tf.fd, /*num_frames=*/2);
    auto shared_dev = std::make_unique<FakeDrmDevice>(&fixture.hwc.GetResMan());
    shared_dev->GetFakeAtomicCommitSink()->SetDriveStateManager(true);
    auto* internal_conn = shared_dev->AddPipelineResources(
        /*is_external=*/false);
    ext_conn = shared_dev->AddPipelineResources(/*is_external=*/true);
    ext_conn->SetConnected(false);
    shared_dev->SetResourceConnectorIds(
        {internal_conn->GetId(), ext_conn->GetId()});
    shared_dev_ptr = shared_dev.get();
    fixture.AddDeviceToResMan(std::move(shared_dev));
    fixture.InitResManForTest();

    int fds[2] = {-1, -1};
    EXPECT_EQ(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, fds), 0);
    auto uevent = UEvent::CreateInstanceWithFd(MakeUniqueFd(fds[0]));
    write_fd = MakeUniqueFd(fds[1]);
    fixture.StartUEventListenerForTest(std::move(uevent));
  }
};

}  // namespace

TEST_F(DrmHwcTest, EarlyBootAnimationDefersExternalHotplugWhileRunning) {
  constexpr int kStartSettleMs = 30;
  constexpr int kMidAnimCheckMs = 80;
  DeferredHotplugTestEnv env(*this);
  const std::string hotplug_uevent = MakeHotplugUeventPacket();

  hwc.StartEarlyBootAnimation();
  std::this_thread::sleep_for(std::chrono::milliseconds(kStartSettleMs));

  env.ext_conn->ResetUpdateModesCallCount();
  env.ext_conn->SetConnected(true);
  env.ext_conn->SetModes({CreateFakeDrmMode()});
  ASSERT_EQ(write(*env.write_fd, hotplug_uevent.data(), hotplug_uevent.size()),
            static_cast<ssize_t>(hotplug_uevent.size()));

  std::this_thread::sleep_for(std::chrono::milliseconds(kMidAnimCheckMs));
  EXPECT_EQ(GetAttachedPipelineCount(env.ext_conn), 0U);
  EXPECT_EQ(env.ext_conn->GetUpdateModesCallCount(), 0U);

  hwc.WaitForCompletionAndStopEarlyBootAnimation();
  env.shared_dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  DeInitResManForTest();
}

TEST_F(DrmHwcTest, EarlyBootAnimationFlushesDeferredHotplugOnStop) {
  constexpr int kStartSettleMs = 30;
  DeferredHotplugTestEnv env(*this);
  const std::string hotplug_uevent = MakeHotplugUeventPacket();

  hwc.StartEarlyBootAnimation();
  std::this_thread::sleep_for(std::chrono::milliseconds(kStartSettleMs));

  env.ext_conn->SetConnected(true);
  env.ext_conn->SetModes({CreateFakeDrmMode()});
  ASSERT_EQ(write(*env.write_fd, hotplug_uevent.data(), hotplug_uevent.size()),
            static_cast<ssize_t>(hotplug_uevent.size()));

  hwc.WaitForCompletionAndStopEarlyBootAnimation();

  EXPECT_EQ(GetAttachedPipelineCount(env.ext_conn), 1U);
  EXPECT_TRUE(hwc.GetConstDisplay(1));

  env.shared_dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  DeInitResManForTest();
}

TEST_F(DrmHwcTest, StopEarlyBootAnimationFlushesDeferredHotplug) {
  constexpr int kStartSettleMs = 30;
  constexpr int kUeventDeferSettleMs = 30;
  DeferredHotplugTestEnv env(*this);
  const std::string hotplug_uevent = MakeHotplugUeventPacket();

  hwc.StartEarlyBootAnimation();
  std::this_thread::sleep_for(std::chrono::milliseconds(kStartSettleMs));

  env.ext_conn->SetConnected(true);
  env.ext_conn->SetModes({CreateFakeDrmMode()});
  ASSERT_EQ(write(*env.write_fd, hotplug_uevent.data(), hotplug_uevent.size()),
            static_cast<ssize_t>(hotplug_uevent.size()));
  std::this_thread::sleep_for(std::chrono::milliseconds(kUeventDeferSettleMs));

  hwc.StopEarlyBootAnimation();

  EXPECT_FALSE(hwc.IsEarlyBootAnimationActive());
  EXPECT_EQ(GetAttachedPipelineCount(env.ext_conn), 1U);
  EXPECT_TRUE(hwc.GetConstDisplay(1));

  env.shared_dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  DeInitResManForTest();
}

TEST_F(DrmHwcTest, FlushDeferredHotplugSchedulesSettleReprobeWhenUnsettled) {
  constexpr int kStartSettleMs = 30;
  constexpr int kUeventDeferSettleMs = 30;
  DeferredHotplugTestEnv env(*this);
  const std::string hotplug_uevent = MakeHotplugUeventPacket();

  hwc.StartEarlyBootAnimation();
  std::this_thread::sleep_for(std::chrono::milliseconds(kStartSettleMs));

  env.ext_conn->ResetUpdateModesCallCount();
  env.ext_conn->SetConnected(true);
  env.ext_conn->SetModes({});
  env.ext_conn->SetUpdateModesHook([ext = env.ext_conn]() {
    if (ext->GetUpdateModesCallCount() >= 2U) {
      ext->SetModes({CreateFakeDrmMode()});
    }
  });
  ASSERT_EQ(write(*env.write_fd, hotplug_uevent.data(), hotplug_uevent.size()),
            static_cast<ssize_t>(hotplug_uevent.size()));
  std::this_thread::sleep_for(std::chrono::milliseconds(kUeventDeferSettleMs));

  hwc.StopEarlyBootAnimation();
  WaitDeferredHotplugSettle();

  EXPECT_EQ(env.ext_conn->GetUpdateModesCallCount(), 2U);
  EXPECT_EQ(GetAttachedPipelineCount(env.ext_conn), 1U);
  EXPECT_TRUE(hwc.GetConstDisplay(1));

  env.shared_dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  DeInitResManForTest();
}

namespace {

void ConfigureNvtDelayedEdid(FakeDrmConnector* conn) {
  constexpr size_t kEdidSize = 128;
  constexpr size_t kEdidHeaderSize = 8;
  constexpr size_t kEdidMfgByte0Index = 8;
  constexpr size_t kEdidMfgByte1Index = 9;
  constexpr size_t kEdidVersionIndex = 18;
  constexpr size_t kEdidRevisionIndex = 19;
  constexpr size_t kEdidChecksumIndex = 127;
  constexpr uint8_t kNvtMfgByte0 = 0x3A;
  constexpr uint8_t kNvtMfgByte1 = 0xD4;
  constexpr uint8_t kEdidVersion1 = 1;
  constexpr uint8_t kEdidRevision3 = 3;
  std::vector<uint8_t> nvt_edid(kEdidSize, 0);
  constexpr uint8_t kEdidHeader[kEdidHeaderSize] = {0x00, 0xFF, 0xFF, 0xFF,
                                                    0xFF, 0xFF, 0xFF, 0x00};
  std::memcpy(nvt_edid.data(), kEdidHeader, sizeof(kEdidHeader));
  nvt_edid[kEdidMfgByte0Index] = kNvtMfgByte0;
  nvt_edid[kEdidMfgByte1Index] = kNvtMfgByte1;
  nvt_edid[kEdidVersionIndex] = kEdidVersion1;
  nvt_edid[kEdidRevisionIndex] = kEdidRevision3;
  uint8_t sum = 0;
  for (size_t i = 0; i < kEdidChecksumIndex; ++i) {
    sum = static_cast<uint8_t>(sum + nvt_edid[i]);
  }
  nvt_edid[kEdidChecksumIndex] = static_cast<uint8_t>(0U - sum);
  conn->SetEdidBlobData(std::move(nvt_edid));
}

}  // namespace

TEST_F(DrmHwcTest, EarlyBootAnimationDefersDelayedEdidRecoveryUntilStopped) {
  constexpr int kRecoveryExpireWaitMs = 50;
  const ScopedTestProperty recovery_delay("vendor.hwc.delayed_edid_recovery_ms",
                                          "10");
  DeferredHotplugTestEnv env(*this);
  ConfigureNvtDelayedEdid(env.ext_conn);
  env.ext_conn->SetConnected(true);
  RunUpdateFrontendDisplays();
  env.shared_dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  hwc.FlushHotplugEvents();
  hwc.hotplug_events.clear();

  hwc.StartEarlyBootAnimation();
  TriggerDelayedEdidRecovery();
  std::this_thread::sleep_for(std::chrono::milliseconds(kRecoveryExpireWaitMs));

  EXPECT_EQ(GetAttachedPipelineCount(env.ext_conn), 1U);
  EXPECT_TRUE(hwc.hotplug_events.empty());

  hwc.StopEarlyBootAnimation();
  WaitDelayedEdidRecovery();

  ASSERT_EQ(hwc.hotplug_events.size(), 2U);
  EXPECT_EQ(hwc.hotplug_events[0].second, DrmHwc::DisplayStatus::kDisconnected);
  EXPECT_EQ(hwc.hotplug_events[1].second, DrmHwc::DisplayStatus::kConnected);

  env.shared_dev_ptr->GetFakeAtomicCommitSink()->ClearHistory();
  DeInitResManForTest();
}

TEST_F(DrmHwcTest,
       StartEarlyBootAnimationReinitializesAfterPreviousAnimationStopped) {
  TemporaryFile tf;
  WriteValidRawAnimationFile(tf.fd, /*num_frames=*/2);

  const ScopedTestProperty enable_prop("vendor.hwc.drm.bootanim.enable", "1");
  const ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");
  const ScopedTestProperty hold_prop("vendor.hwc.drm.early_boot_hold_ms", "0");
  const ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);

  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  ASSERT_NE(primary_pipe, nullptr);
  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  hwc.StartEarlyBootAnimation();
  hwc.WaitForCompletionAndStopEarlyBootAnimation();

  Properties::SetEarlyBootAnimationCompleted(false);
  auto* sink = fake_device->GetFakeAtomicCommitSink();
  sink->ClearHistory();

  {
    auto get_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    if (get_display_result) {
      EXPECT_TRUE(hwc.InitEarlyBootAnimation(&get_display_result->Get()));
    }
  }
  hwc.StartEarlyBootAnimation();
  hwc.WaitForCompletionAndStopEarlyBootAnimation();

  EXPECT_GE(sink->GetCommitHistory().size(), 2U);
  sink->ClearHistory();
}

namespace {

class CountingWaitStateManager : public DrmAtomicStateManager {
 public:
  explicit CountingWaitStateManager(DrmDisplayPipeline* pipe)
      : DrmAtomicStateManager(pipe) {
  }

  void SetOnWaitHook(std::function<void()> hook) {
    on_wait_hook_ = std::move(hook);
  }

  void WaitLastFrame() override {
    if (on_wait_hook_) {
      on_wait_hook_();
    }
    DrmAtomicStateManager::WaitLastFrame();
  }

 private:
  std::function<void()> on_wait_hook_;
};

class DumbBufferTrackingFakeDevice : public FakeDrmDevice {
 public:
  explicit DumbBufferTrackingFakeDevice(ResourceManager* res_man)
      : FakeDrmDevice(res_man) {
  }

  std::optional<BufferInfo> CreateDumbBuffer(uint32_t width, uint32_t height,
                                             uint32_t format,
                                             uint32_t prime_fd_flags) override {
    auto bo = FakeDrmDevice::CreateDumbBuffer(width, height, format,
                                              prime_fd_flags);
    if (bo.has_value()) {
      dumb_fds_.push_back(bo->prime_fds[0]);
    }
    return bo;
  }

  const std::vector<int>& GetDumbFds() const {
    return dumb_fds_;
  }

 private:
  std::vector<int> dumb_fds_;
};

}  // namespace

TEST_F(DrmHwcTest, EarlyBootAnimationSubmitsNonBlockingPageflipCommits) {
  constexpr uint32_t kNumTestFrames = 4;
  TemporaryFile tf;
  WriteValidRawAnimationFile(tf.fd, kNumTestFrames, /*fps=*/kTestRefresh60Hz);

  const ScopedTestProperty enable_prop("vendor.hwc.drm.bootanim.enable", "1");
  const ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");
  const ScopedTestProperty hold_prop("vendor.hwc.drm.early_boot_hold_ms", "0");
  const ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);

  auto primary_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh120Hz, DRM_MODE_TYPE_PREFERRED,
                         "1080p120")},
      /*is_external=*/false);
  ASSERT_NE(primary_pipe, nullptr);
  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  auto* sink = fake_device->GetFakeAtomicCommitSink();
  sink->ClearHistory();

  hwc.StartEarlyBootAnimation();
  hwc.WaitForCompletionAndStopEarlyBootAnimation();

  const auto& history = sink->GetCommitHistory();
  ASSERT_EQ(history.size(), kNumTestFrames);
  for (const auto& frame_commit : history) {
    ASSERT_FALSE(frame_commit.empty());
    EXPECT_FALSE(frame_commit.front().blocking);
  }
  sink->ClearHistory();
}

TEST_F(DrmHwcTest,
       EarlyBootAnimationCopiesSecondBufferBeforeWaitingForFirstFlip) {
  constexpr uint32_t kNumTestFrames = 3;
  TemporaryFile tf;
  WriteValidRawAnimationFile(tf.fd, kNumTestFrames, /*fps=*/kTestRefresh60Hz);

  const ScopedTestProperty enable_prop("vendor.hwc.drm.bootanim.enable", "1");
  const ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");
  const ScopedTestProperty hold_prop("vendor.hwc.drm.early_boot_hold_ms", "0");
  const ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);

  // Hand ownership to the fixture so the device outlives the display pipeline
  // until TearDown() unbinds it.
  auto tracking_dev_owner = std::make_unique<DumbBufferTrackingFakeDevice>(
      &hwc.GetResMan());
  auto* tracking_dev = tracking_dev_owner.get();
  fake_device = std::move(tracking_dev_owner);
  auto* sink = tracking_dev->GetFakeAtomicCommitSink();
  sink->SetDriveStateManager(true);
  tracking_dev
      ->AddPipelineResourcesWithModes({CreateFakeDrmMode(kTestAnimWidth,
                                                         kTestAnimHeight,
                                                         kTestRefresh120Hz)},
                                      /*is_external=*/false);
  std::shared_ptr<DrmDisplayPipeline>
      primary_pipe = tracking_dev->GetBackend().CreatePipeline(
          *tracking_dev->GetConnectors().back());
  ASSERT_NE(primary_pipe, nullptr);

  auto wait_mgr = std::make_unique<CountingWaitStateManager>(
      primary_pipe.get());
  auto* wait_mgr_ptr = wait_mgr.get();
  primary_pipe->atomic_state_manager = std::move(wait_mgr);

  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  // Sample animation buffer 1 at the last WaitLastFrame() issued while only
  // frame 0 has been committed, i.e. when frame 1 blocks on frame 0's flip.
  // EarlyBootAnimation allocates its two scanout buffers after the modeset
  // buffers, so animation buffer 1 is the most recently created dumb buffer.
  const size_t commits_before_start = sink->GetExecuteCommitCount();
  uint8_t second_buf_byte_before_frame1_wait = 0;
  wait_mgr_ptr->SetOnWaitHook([&]() {
    if (sink->GetExecuteCommitCount() == commits_before_start + 1 &&
        !tracking_dev->GetDumbFds().empty() &&
        pread(tracking_dev->GetDumbFds().back(),
              &second_buf_byte_before_frame1_wait, 1, 0) != 1) {
      second_buf_byte_before_frame1_wait = 0;
    }
  });

  hwc.StartEarlyBootAnimation();
  hwc.WaitForCompletionAndStopEarlyBootAnimation();
  wait_mgr_ptr->SetOnWaitHook(nullptr);

  ASSERT_GE(tracking_dev->GetDumbFds().size(), 2U);
  EXPECT_EQ(second_buf_byte_before_frame1_wait, kTestPixelByte);
  sink->ClearHistory();
}

TEST_F(DrmHwcTest,
       EarlyBootAnimationWaitsForFinalFlipBeforeSignalingCompletion) {
  constexpr uint32_t kNumTestFrames = 4;
  TemporaryFile tf;
  WriteValidRawAnimationFile(tf.fd, kNumTestFrames, /*fps=*/kTestRefresh60Hz);

  const ScopedTestProperty
      disable_on_bind_prop("vendor.hwc.drm.bootanim.enable", "0");
  const ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");
  const ScopedTestProperty hold_prop("vendor.hwc.drm.early_boot_hold_ms", "0");
  const ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);

  auto primary_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh120Hz, DRM_MODE_TYPE_PREFERRED,
                         "1080p120")},
      /*is_external=*/false);
  ASSERT_NE(primary_pipe, nullptr);

  auto wait_mgr = std::make_unique<CountingWaitStateManager>(
      primary_pipe.get());
  auto* wait_mgr_ptr = wait_mgr.get();
  primary_pipe->atomic_state_manager = std::move(wait_mgr);

  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  const ScopedTestProperty enable_prop("vendor.hwc.drm.bootanim.enable", "1");
  auto get_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
  ASSERT_TRUE(get_display_result);
  auto anim = EarlyBootAnimation::CreateInstance(
      get_display_result ? &get_display_result->Get() : nullptr);
  ASSERT_NE(anim, nullptr);

  // Stop the fake sink from issuing its own pre-commit WaitLastFrame() so every
  // observed wait comes from EarlyBootAnimation itself.
  auto* sink = fake_device->GetFakeAtomicCommitSink();
  sink->SetDriveStateManager(false);
  sink->ClearHistory();
  const size_t commits_before_start = sink->GetExecuteCommitCount();
  std::atomic<size_t> commits_at_last_wait{0};
  wait_mgr_ptr->SetOnWaitHook(
      [&]() { commits_at_last_wait.store(sink->GetExecuteCommitCount()); });

  ASSERT_TRUE(anim->Start());
  anim->WaitForCompletion();
  const size_t commits_at_final_wait = commits_at_last_wait.load() -
                                       commits_before_start;
  anim->Stop();
  wait_mgr_ptr->SetOnWaitHook(nullptr);

  EXPECT_EQ(commits_at_final_wait, kNumTestFrames);
  sink->ClearHistory();
}

TEST_F(DrmHwcTest,
       EarlyBootAnimationLocksMainAndDisplaysMutexInStartPresentStop) {
  constexpr uint32_t kNumTestFrames = 3;
  constexpr size_t kExpectedCommitHooks = kNumTestFrames + 1U;
  TemporaryFile tf;
  WriteValidRawAnimationFile(tf.fd, kNumTestFrames, /*fps=*/kTestRefresh60Hz);

  const ScopedTestProperty
      disable_on_bind_prop("vendor.hwc.drm.bootanim.enable", "0");
  const ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");
  const ScopedTestProperty hold_prop("vendor.hwc.drm.early_boot_hold_ms", "0");
  const ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);

  // Provide 60Hz preferred and 120Hz candidate so Start() switches configs
  // under both locks before PresentFrame() runs.
  auto primary_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60"),
       CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh120Hz, 0, "1080p120")},
      /*is_external=*/false);
  ASSERT_NE(primary_pipe, nullptr);

  auto wait_mgr = std::make_unique<CountingWaitStateManager>(
      primary_pipe.get());
  auto* wait_mgr_ptr = wait_mgr.get();
  primary_pipe->atomic_state_manager = std::move(wait_mgr);

  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  HwcDisplay* primary_display = nullptr;
  {
    auto get_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    if (get_display_result) {
      primary_display = &get_display_result->Get();
    }
  }
  ASSERT_NE(primary_display, nullptr);

  auto* sink = fake_device->GetFakeAtomicCommitSink();
  sink->SetDriveStateManager(false);
  sink->ClearHistory();

  size_t commit_hook_calls = 0;
  std::atomic<size_t> commits_with_both_locks_held{0};
  sink->SetExecuteCommitHook(
      [&](const std::vector<std::pair<AtomicStateManager*, AtomicCommitArgs>>&
              commit_args) {
        std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>> results;
        results.reserve(commit_args.size());
        for (const auto& [manager, _] : commit_args) {
          results.emplace_back(manager, AtomicCommitResult{});
        }
        ++commit_hook_calls;
        if (AreMainAndDisplaysLocksHeld()) {
          ++commits_with_both_locks_held;
        }
        return CommitStatusOr<
            std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>>>(
            results);
      });

  const ScopedTestProperty enable_prop("vendor.hwc.drm.bootanim.enable", "1");
  auto anim = EarlyBootAnimation::CreateInstance(primary_display, &hwc);
  ASSERT_NE(anim, nullptr);

  ASSERT_TRUE(anim->Start());
  anim->WaitForCompletion();

  std::atomic<size_t> stop_waits{0};
  std::atomic<size_t> stop_waits_with_both_locks_held{0};
  wait_mgr_ptr->SetOnWaitHook([&]() {
    ++stop_waits;
    if (AreMainAndDisplaysLocksHeld()) {
      ++stop_waits_with_both_locks_held;
    }
  });
  anim->Stop();

  wait_mgr_ptr->SetOnWaitHook(nullptr);
  sink->SetExecuteCommitHook(nullptr);

  EXPECT_EQ(commit_hook_calls, kExpectedCommitHooks);
  EXPECT_EQ(commits_with_both_locks_held.load(), kExpectedCommitHooks);
  EXPECT_EQ(stop_waits.load(), 1U);
  EXPECT_EQ(stop_waits_with_both_locks_held.load(), 1U);
  sink->ClearHistory();
}

TEST_F(DrmHwcTest, ParseMstPathRejectsEmptyString) {
  EXPECT_FALSE(DrmConnector::ParseMstPath("").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath(" ").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("           ").has_value());
}

TEST_F(DrmHwcTest, ParseMstPathRejectsNullOnlyBlobs) {
  constexpr size_t kSingleNullLen = 1;
  constexpr size_t kMultiNullLen = 3;

  EXPECT_FALSE(
      DrmConnector::ParseMstPath(std::string_view("\0", kSingleNullLen))
          .has_value());
  EXPECT_FALSE(
      DrmConnector::ParseMstPath(std::string_view("\0\0\0", kMultiNullLen))
          .has_value());
}

TEST_F(DrmHwcTest, ParseMstPathRejectsMalformedPrefix) {
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst6-2-1").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("MST:6-2-1").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("ms").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("6-2-1").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("path:6-2-1").has_value());
}

TEST_F(DrmHwcTest, ParseMstPathRejectsMalformedBranchDelimiters) {
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:6").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:6-").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst::6-2-1").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:-6-2-1").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:6-2-1-").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:6--2").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:---").has_value());
}

TEST_F(DrmHwcTest, ParseMstPathRejectsNonNumericPortTokens) {
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:c7").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:6-b-1").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:6-2a").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:6- -2- -1").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:6 -2-1").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:6-'2'-1").has_value());
}

TEST_F(DrmHwcTest, ParseMstPathRejectsEmbeddedNullByte) {
  constexpr size_t kEmbeddedNullLen = 11;

  EXPECT_FALSE(DrmConnector::ParseMstPath(
                   std::string_view("mst:6-\0-2-1", kEmbeddedNullLen))
                   .has_value());
}

TEST_F(DrmHwcTest, ParseMstPathRejectsOutOfRangePortNumbers) {
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:0-2-1").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:6-0-1").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:6-2-0").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:4294967296-1").has_value());
  EXPECT_FALSE(DrmConnector::ParseMstPath("mst:6-4294967296").has_value());
}

TEST_F(DrmHwcTest, ParseMstPathParsesMultiHopTopology) {
  constexpr uint32_t kBaseIdSix = 6;
  constexpr uint32_t kBaseIdNinetyFive = 95;
  constexpr uint32_t kPortOne = 1;
  constexpr uint32_t kPortTwo = 2;
  constexpr uint32_t kPortEight = 8;

  const DrmConnector::MstPath expected_one_hop{
      .base_connector_id = kBaseIdNinetyFive,
      .ports = {kPortOne},
  };
  const DrmConnector::MstPath expected_two_hop{
      .base_connector_id = kBaseIdSix,
      .ports = {kPortTwo, kPortOne},
  };
  const DrmConnector::MstPath expected_three_hop{
      .base_connector_id = kBaseIdNinetyFive,
      .ports = {kPortOne, kPortEight, kPortTwo},
  };

  EXPECT_EQ(DrmConnector::ParseMstPath("mst:95-1"), expected_one_hop);
  EXPECT_EQ(DrmConnector::ParseMstPath("mst:6-2-1"), expected_two_hop);
  EXPECT_EQ(DrmConnector::ParseMstPath("mst:95-1-8-2"), expected_three_hop);
}

TEST_F(DrmHwcTest, ParseMstPathStripsTrailingNullBytes) {
  constexpr uint32_t kBaseIdSix = 6;
  constexpr uint32_t kPortOne = 1;
  constexpr uint32_t kPortTwo = 2;
  constexpr size_t kSingleTrailingNullLen = 10;
  constexpr size_t kMultiTrailingNullLen = 11;

  const DrmConnector::MstPath expected_two_hop{
      .base_connector_id = kBaseIdSix,
      .ports = {kPortTwo, kPortOne},
  };

  EXPECT_EQ(DrmConnector::ParseMstPath(
                std::string_view("mst:6-2-1\0", kSingleTrailingNullLen)),
            expected_two_hop);
  EXPECT_EQ(DrmConnector::ParseMstPath(
                std::string_view("mst:6-2-1\0\0", kMultiTrailingNullLen)),
            expected_two_hop);

  constexpr std::array<char, 9> kRawChars = {'m', 's', 't', ':', '6',
                                             '-', '2', '-', '1'};
  EXPECT_EQ(DrmConnector::ParseMstPath(
                std::string_view(kRawChars.data(), kRawChars.size())),
            expected_two_hop);
}

TEST_F(DrmHwcTest, GetPhysicalPortBaseIdExtractsRootConnectorId) {
  constexpr uint32_t kBaseIdNinetyFive = 95;

  FakeDrmConnector mst_conn(fake_device.get(), kBaseIdNinetyFive,
                            /*is_external=*/true, kFakeConnectorMmWidth,
                            kFakeConnectorMmHeight, kBaseIdNinetyFive, 0);
  EXPECT_FALSE(mst_conn.GetPhysicalPortBaseId().has_value());
  mst_conn.SetMstPath("mst:95-1-8");
  EXPECT_EQ(mst_conn.GetPhysicalPortBaseId(), kBaseIdNinetyFive);
}

TEST_F(DrmHwcTest, IsMstRecognizesAttachedPathPropertyEvenWhenBlobValueIsZero) {
  constexpr uint32_t kMstConnectorId = 361;

  FakeDrmConnector mst_conn(fake_device.get(), kFirstEncoderId,
                            /*is_external=*/true, kFakeConnectorMmWidth,
                            kFakeConnectorMmHeight, kMstConnectorId, 0);
  EXPECT_FALSE(mst_conn.IsMst());
  mst_conn.SetMstPath("");
  EXPECT_TRUE(mst_conn.IsMst());
  EXPECT_FALSE(mst_conn.GetMstPath().has_value());
}

TEST_F(DrmHwcTest, InitializeConnectorPortsAssignsZeroToInternalPanel) {
  constexpr uint32_t kDp1ConnId = 140;
  constexpr uint32_t kEdp1ConnId = 150;

  auto* dp1 = fake_device->AddTypedConnector(kDp1ConnId,
                                             DRM_MODE_CONNECTOR_DisplayPort, 1,
                                             /*is_external=*/true, 0);
  auto* edp1 = fake_device->AddTypedConnector(kEdp1ConnId,
                                              DRM_MODE_CONNECTOR_eDP, 1,
                                              /*is_external=*/false, 1);

  fake_device->InitializeConnectorPorts();

  EXPECT_EQ(edp1->GetIndexInResArray(), 0U);
  EXPECT_EQ(dp1->GetIndexInResArray(), 1U);
}

TEST_F(DrmHwcTest, InitializeConnectorPortsSortsExternalConnectorsCanonically) {
  constexpr uint32_t kHdmi1ConnId = 120;
  constexpr uint32_t kDp2ConnId = 130;
  constexpr uint32_t kDp1ConnId = 140;
  constexpr uint32_t kTypeIdOne = 1;
  constexpr uint32_t kTypeIdTwo = 2;

  auto* hdmi1 = fake_device->AddTypedConnector(kHdmi1ConnId,
                                               DRM_MODE_CONNECTOR_HDMIA,
                                               kTypeIdOne,
                                               /*is_external=*/true, 0);
  auto* dp2 = fake_device->AddTypedConnector(kDp2ConnId,
                                             DRM_MODE_CONNECTOR_DisplayPort,
                                             kTypeIdTwo,
                                             /*is_external=*/true, 1);
  auto* dp1 = fake_device->AddTypedConnector(kDp1ConnId,
                                             DRM_MODE_CONNECTOR_DisplayPort,
                                             kTypeIdOne,
                                             /*is_external=*/true, 2);

  fake_device->InitializeConnectorPorts();

  EXPECT_EQ(dp1->GetIndexInResArray(), 0U);
  EXPECT_EQ(dp2->GetIndexInResArray(), 1U);
  EXPECT_EQ(hdmi1->GetIndexInResArray(), 2U);
}

TEST_F(DrmHwcTest, InitializeConnectorPortsExcludesWritebackConnectors) {
  constexpr uint32_t kWritebackConnId = 110;
  constexpr uint32_t kDp1ConnId = 140;
  constexpr uint32_t kUntouchedWritebackIndex = 9;

  auto* wb = fake_device->AddTypedConnector(kWritebackConnId,
                                            DRM_MODE_CONNECTOR_WRITEBACK, 1,
                                            /*is_external=*/false,
                                            kUntouchedWritebackIndex);
  auto* dp1 = fake_device->AddTypedConnector(kDp1ConnId,
                                             DRM_MODE_CONNECTOR_DisplayPort, 1,
                                             /*is_external=*/true, 1);

  fake_device->InitializeConnectorPorts();

  EXPECT_EQ(dp1->GetIndexInResArray(), 0U);
  EXPECT_EQ(wb->GetIndexInResArray(), kUntouchedWritebackIndex);
}

TEST_F(DrmHwcTest, InitializeConnectorPortsReservesSlotsForIgnoredConnectors) {
  constexpr uint32_t kEdpConnId = 200;
  constexpr uint32_t kIgnoredDp1ConnId = 201;
  constexpr uint32_t kActiveDp2ConnId = 202;
  constexpr uint32_t kTypeIdOne = 1;
  constexpr uint32_t kTypeIdTwo = 2;

  auto* edp = fake_device->AddTypedConnector(kEdpConnId, DRM_MODE_CONNECTOR_eDP,
                                             kTypeIdOne,
                                             /*is_external=*/false, 0);
  auto ignored_dp1 = std::make_unique<FakeDrmConnector>(fake_device.get(),
                                                        kIgnoredDp1ConnId,
                                                        /*is_external=*/true,
                                                        kFakeConnectorMmWidth,
                                                        kFakeConnectorMmHeight,
                                                        kIgnoredDp1ConnId, 1);
  ignored_dp1->InitRawConnector(DRM_MODE_CONNECTOR_DisplayPort, kTypeIdOne);
  auto* ignored_dp1_ptr = ignored_dp1.get();
  fake_device->AddIgnoredConnector(std::move(ignored_dp1));

  auto* active_dp2 = fake_device
                         ->AddTypedConnector(kActiveDp2ConnId,
                                             DRM_MODE_CONNECTOR_DisplayPort,
                                             kTypeIdTwo,
                                             /*is_external=*/true, 2);

  fake_device->InitializeConnectorPorts();

  EXPECT_EQ(edp->GetIndexInResArray(), 0U);
  EXPECT_EQ(ignored_dp1_ptr->GetIndexInResArray(), 1U);
  EXPECT_EQ(active_dp2->GetIndexInResArray(), 2U);
}

TEST_F(DrmHwcTest,
       InitializeConnectorPortsDropsConnectorsExceedingMaxPortsPerDevice) {
  constexpr uint32_t kTotalOverflowConnectors = 66;
  constexpr uint32_t kBaseConnectorId = 200;
  constexpr uint32_t kMaxPortSlot = DrmDevice::kMaxPortsPerDevice - 1;

  std::vector<FakeDrmConnector*> conns;
  conns.reserve(kTotalOverflowConnectors);
  for (uint32_t i = 0; i < kTotalOverflowConnectors; ++i) {
    conns.push_back(
        fake_device->AddTypedConnector(kBaseConnectorId + i,
                                       DRM_MODE_CONNECTOR_DisplayPort, i + 1,
                                       /*is_external=*/true, i));
  }

  fake_device->InitializeConnectorPorts();

  ASSERT_EQ(fake_device->GetConnectors().size(), DrmDevice::kMaxPortsPerDevice);
  EXPECT_EQ(conns[DrmDevice::kMaxPortsPerDevice - 1]->GetIndexInResArray(),
            kMaxPortSlot);
  EXPECT_EQ(fake_device->GetConnectors().back()->GetId(),
            kBaseConnectorId + DrmDevice::kMaxPortsPerDevice - 1);
}

TEST_F(DrmHwcTest, RefreshConnectorsSortsNewMstBranchesByNormalizedPath) {
  constexpr uint32_t kHdmi1ConnId = 110;
  constexpr uint32_t kDp1RootConnId = 120;
  constexpr uint32_t kEdp1ConnId = 130;
  constexpr uint32_t kMstBranch1ConnId = 201;
  constexpr uint32_t kMstBranch2ConnId = 202;
  constexpr uint32_t kWritebackDynamicConnId = 205;
  constexpr uint32_t kExpectedMstBranch1Port = 3;
  constexpr uint32_t kExpectedMstBranch2Port = 4;

  fake_device->AddTypedConnector(kHdmi1ConnId, DRM_MODE_CONNECTOR_HDMIA, 1,
                                 /*is_external=*/true, 0);
  fake_device->AddTypedConnector(kDp1RootConnId, DRM_MODE_CONNECTOR_DisplayPort,
                                 1, /*is_external=*/true, 1);
  fake_device->AddTypedConnector(kEdp1ConnId, DRM_MODE_CONNECTOR_eDP, 1,
                                 /*is_external=*/false, 2);
  fake_device->InitializeConnectorPorts();

  fake_device->SetConnectorConfigCallback([](FakeDrmConnector& conn) {
    if (conn.GetId() == kMstBranch1ConnId) {
      constexpr size_t kNullTerminatedPathLen = 10;
      conn.SetMstPath(std::string("mst:120-1\0", kNullTerminatedPathLen));
    } else if (conn.GetId() == kMstBranch2ConnId) {
      conn.SetMstPath("mst:120-2");
    } else if (conn.GetId() == kWritebackDynamicConnId) {
      conn.InitRawConnector(DRM_MODE_CONNECTOR_WRITEBACK, 1);
    }
  });

  // Enumerate kMstBranch2ConnId ("mst:120-2") before kMstBranch1ConnId
  // ("mst:120-1") to verify batch MST discovery sorts by normalized MstPath.
  fake_device->SetResourceConnectorIds({kHdmi1ConnId, kDp1RootConnId,
                                        kEdp1ConnId, kWritebackDynamicConnId,
                                        kMstBranch2ConnId, kMstBranch1ConnId});
  fake_device->RefreshConnectors();

  ASSERT_EQ(fake_device->GetConnectors().size(), 5U);
  EXPECT_EQ(fake_device->GetConnectors()[3]->GetIndexInResArray(),
            kExpectedMstBranch2Port);
  EXPECT_EQ(fake_device->GetConnectors()[4]->GetIndexInResArray(),
            kExpectedMstBranch1Port);
}

TEST_F(DrmHwcTest, RefreshConnectorsReusesStickyDynamicPortOnMstReplug) {
  constexpr uint32_t kEdpConnId = 100;
  constexpr uint32_t kDpRootConnId = 101;
  constexpr uint32_t kMstBranch1ConnId = 201;
  constexpr uint32_t kMstBranch2ConnId = 202;
  constexpr uint32_t kMstBranch1ReplugConnId = 203;
  constexpr uint32_t kExpectedBranch1Port = 2;

  InitStandardNativePorts(kEdpConnId, kDpRootConnId);
  fake_device->SetConnectorConfigCallback([](FakeDrmConnector& conn) {
    if (conn.GetId() == kMstBranch1ConnId ||
        conn.GetId() == kMstBranch1ReplugConnId) {
      conn.SetMstPath("mst:101-1");
    } else if (conn.GetId() == kMstBranch2ConnId) {
      conn.SetMstPath("mst:101-2");
    }
  });

  fake_device->SetResourceConnectorIds(
      {kEdpConnId, kDpRootConnId, kMstBranch1ConnId, kMstBranch2ConnId});
  fake_device->RefreshConnectors();
  ASSERT_EQ(fake_device->GetConnectors().size(), 4U);
  EXPECT_EQ(fake_device->GetConnectors()[2]->GetIndexInResArray(),
            kExpectedBranch1Port);

  fake_device->SetResourceConnectorIds(
      {kEdpConnId, kDpRootConnId, kMstBranch2ConnId});
  fake_device->RefreshConnectors();

  fake_device->SetResourceConnectorIds(
      {kEdpConnId, kDpRootConnId, kMstBranch2ConnId, kMstBranch1ReplugConnId});
  fake_device->RefreshConnectors();
  ASSERT_EQ(fake_device->GetConnectors().size(), 4U);
  EXPECT_EQ(fake_device->GetConnectors()[3]->GetId(), kMstBranch1ReplugConnId);
  EXPECT_EQ(fake_device->GetConnectors()[3]->GetIndexInResArray(),
            kExpectedBranch1Port);
}

TEST_F(DrmHwcTest,
       RefreshConnectorsReclaimsStickyPortWhenMstIdReplacedInSamePass) {
  constexpr uint32_t kEdpConnId = 100;
  constexpr uint32_t kDpRootConnId = 101;
  constexpr uint32_t kMstInitialConnId = 201;
  constexpr uint32_t kMstReplacementConnId = 204;
  constexpr uint32_t kExpectedBranch1Port = 2;

  InitStandardNativePorts(kEdpConnId, kDpRootConnId);
  fake_device->SetConnectorConfigCallback([](FakeDrmConnector& conn) {
    if (conn.GetId() == kMstInitialConnId ||
        conn.GetId() == kMstReplacementConnId) {
      conn.SetMstPath("mst:101-1");
    }
  });

  fake_device->SetResourceConnectorIds(
      {kEdpConnId, kDpRootConnId, kMstInitialConnId});
  fake_device->RefreshConnectors();
  ASSERT_EQ(fake_device->GetConnectors().size(), 3U);
  EXPECT_EQ(fake_device->GetConnectors()[2]->GetIndexInResArray(),
            kExpectedBranch1Port);

  fake_device->SetResourceConnectorIds(
      {kEdpConnId, kDpRootConnId, kMstReplacementConnId});
  fake_device->RefreshConnectors();
  ASSERT_EQ(fake_device->GetConnectors().size(), 3U);
  EXPECT_EQ(fake_device->GetConnectors()[2]->GetId(), kMstReplacementConnId);
  EXPECT_EQ(fake_device->GetConnectors()[2]->GetIndexInResArray(),
            kExpectedBranch1Port);
}

TEST_F(DrmHwcTest,
       RefreshConnectorsAssignsDistinctPortsOnSimultaneousMstPathCollision) {
  constexpr uint32_t kEdpConnId = 100;
  constexpr uint32_t kDpRootConnId = 101;
  constexpr uint32_t kDupConnAId = 301;
  constexpr uint32_t kDupConnBId = 302;
  constexpr uint32_t kFirstDynamicPort = 2;
  constexpr uint32_t kSecondDynamicPort = 3;

  InitStandardNativePorts(kEdpConnId, kDpRootConnId);
  fake_device->SetConnectorConfigCallback([](FakeDrmConnector& conn) {
    if (conn.GetId() == kDupConnAId || conn.GetId() == kDupConnBId) {
      conn.SetMstPath("mst:101-1");
    }
  });

  fake_device->SetResourceConnectorIds(
      {kEdpConnId, kDpRootConnId, kDupConnAId, kDupConnBId});
  fake_device->RefreshConnectors();
  ASSERT_EQ(fake_device->GetConnectors().size(), 4U);
  EXPECT_EQ(fake_device->GetConnectors()[2]->GetIndexInResArray(),
            kFirstDynamicPort);
  EXPECT_EQ(fake_device->GetConnectors()[3]->GetIndexInResArray(),
            kSecondDynamicPort);
}

TEST_F(DrmHwcTest,
       RefreshConnectorsEvictsOldestInactiveStickyPortWhenPoolExhausted) {
  constexpr uint32_t kEdpConnId = 100;
  constexpr uint32_t kDpRootConnId = 101;
  constexpr uint32_t kFirstDynamicPort = 2;
  constexpr uint32_t kSecondDynamicPort = 3;
  constexpr uint32_t kDynamicPoolCount = DrmDevice::kMaxPortsPerDevice -
                                         kFirstDynamicPort;
  constexpr uint32_t kLruBaseConnId = 400;
  constexpr uint32_t kRefreshFirstStickyConnId = 500;
  constexpr uint32_t kOverflowNewPathConnId = 501;
  constexpr uint32_t kVerifyPreservedStickyConnId = 502;

  InitStandardNativePorts(kEdpConnId, kDpRootConnId);
  fake_device->SetConnectorConfigCallback([](FakeDrmConnector& conn) {
    const uint32_t id = conn.GetId();
    if (id >= kLruBaseConnId && id < kLruBaseConnId + kDynamicPoolCount) {
      conn.SetMstPath("mst:101-" + std::to_string((id - kLruBaseConnId) + 1));
    } else if (id == kRefreshFirstStickyConnId ||
               id == kVerifyPreservedStickyConnId) {
      conn.SetMstPath("mst:101-1");
    } else if (id == kOverflowNewPathConnId) {
      conn.SetMstPath("mst:101-99");
    }
  });

  for (uint32_t i = 0; i < kDynamicPoolCount; ++i) {
    fake_device->SetResourceConnectorIds(
        {kEdpConnId, kDpRootConnId, kLruBaseConnId + i});
    fake_device->RefreshConnectors();
  }

  // Touch "mst:101-1" (slot 2) so slot 3 ("mst:101-2") becomes the oldest
  // inactive sticky slot, then disconnect all dynamic connectors.
  fake_device->SetResourceConnectorIds(
      {kEdpConnId, kDpRootConnId, kRefreshFirstStickyConnId});
  fake_device->RefreshConnectors();
  fake_device->SetResourceConnectorIds({kEdpConnId, kDpRootConnId});
  fake_device->RefreshConnectors();

  fake_device->SetResourceConnectorIds({kEdpConnId, kDpRootConnId,
                                        kOverflowNewPathConnId,
                                        kVerifyPreservedStickyConnId});
  fake_device->RefreshConnectors();
  ASSERT_EQ(fake_device->GetConnectors().size(), 4U);
  EXPECT_EQ(fake_device->GetConnectors()[2]->GetIndexInResArray(),
            kSecondDynamicPort);
  EXPECT_EQ(fake_device->GetConnectors()[3]->GetIndexInResArray(),
            kFirstDynamicPort);
}

TEST_F(DrmHwcTest,
       RefreshConnectorsDropsNewDynamicConnectorWhenAllPortSlotsActive) {
  constexpr uint32_t kEdpConnId = 100;
  constexpr uint32_t kDpRootConnId = 101;
  constexpr uint32_t kFirstDynamicPort = 2;
  constexpr uint32_t kDynamicPoolCount = DrmDevice::kMaxPortsPerDevice -
                                         kFirstDynamicPort;
  constexpr uint32_t kActiveBaseConnId = 600;
  constexpr uint32_t kOverflowSimultaneousConnId = 700;

  InitStandardNativePorts(kEdpConnId, kDpRootConnId);
  fake_device->SetConnectorConfigCallback([](FakeDrmConnector& conn) {
    const uint32_t id = conn.GetId();
    if (id >= kActiveBaseConnId && id <= kOverflowSimultaneousConnId) {
      conn.SetMstPath("mst:101-" +
                      std::to_string((id - kActiveBaseConnId) + 1));
    }
  });

  std::vector<uint32_t> active_ids = {kEdpConnId, kDpRootConnId};
  for (uint32_t i = 0; i < kDynamicPoolCount; ++i) {
    active_ids.push_back(kActiveBaseConnId + i);
  }
  active_ids.push_back(kOverflowSimultaneousConnId);

  fake_device->SetResourceConnectorIds(active_ids);
  fake_device->RefreshConnectors();

  ASSERT_EQ(fake_device->GetConnectors().size(), DrmDevice::kMaxPortsPerDevice);
  EXPECT_EQ(fake_device->GetConnectors().back()->GetId(),
            kActiveBaseConnId + kDynamicPoolCount - 1);
  EXPECT_EQ(fake_device->GetConnectors().back()->GetIndexInResArray(),
            DrmDevice::kMaxPortsPerDevice - 1);
}

TEST_F(DrmHwcTest,
       InitializeConnectorPortsSeparatesUnpopulatedPathMstFromNativePorts) {
  constexpr uint32_t kVirtual1ConnId = 34;
  constexpr uint32_t kEdp1ConnId = 66;
  constexpr uint32_t kDp1RootConnId = 74;
  constexpr uint32_t kMstDp2ConnId = 348;
  constexpr uint32_t kMstDp3ConnId = 353;
  constexpr uint32_t kTypeIdOne = 1;
  constexpr uint32_t kTypeIdTwo = 2;
  constexpr uint32_t kTypeIdThree = 3;

  auto* virt1 = fake_device->AddTypedConnector(kVirtual1ConnId,
                                               DRM_MODE_CONNECTOR_VIRTUAL,
                                               kTypeIdOne,
                                               /*is_external=*/true);
  auto* edp1 = fake_device->AddTypedConnector(kEdp1ConnId,
                                              DRM_MODE_CONNECTOR_eDP,
                                              kTypeIdOne,
                                              /*is_external=*/false);
  auto* dp1 = fake_device->AddTypedConnector(kDp1RootConnId,
                                             DRM_MODE_CONNECTOR_DisplayPort,
                                             kTypeIdOne, /*is_external=*/true);
  auto* mst_dp2 = fake_device->AddTypedConnector(kMstDp2ConnId,
                                                 DRM_MODE_CONNECTOR_DisplayPort,
                                                 kTypeIdTwo,
                                                 /*is_external=*/true);
  auto* mst_dp3 = fake_device->AddTypedConnector(kMstDp3ConnId,
                                                 DRM_MODE_CONNECTOR_DisplayPort,
                                                 kTypeIdThree,
                                                 /*is_external=*/true);
  mst_dp2->SetMstPath("");
  mst_dp3->SetMstPath("");

  fake_device->InitializeConnectorPorts();

  // GetIndexInResArray() stores the assigned HWC port ID. Because mst_dp2 and
  // mst_dp3 (DRM_MODE_CONNECTOR_DisplayPort = 10) still report IsMst() == true
  // when their PATH property has an empty blob, they are excluded from the
  // static native pool (ports 0..2: edp1=0, dp1=1, virt1[VIRTUAL=15]=2) and
  // assigned dynamic ports starting at native_ports_count_ (3 and 4) instead of
  // sorting ahead of virt1 as native DisplayPort connectors.
  EXPECT_EQ(edp1->GetIndexInResArray(), 0U);
  EXPECT_EQ(dp1->GetIndexInResArray(), 1U);
  EXPECT_EQ(virt1->GetIndexInResArray(), 2U);
  EXPECT_EQ(mst_dp2->GetIndexInResArray(), 3U);
  EXPECT_EQ(mst_dp3->GetIndexInResArray(), 4U);
}

TEST_F(DrmHwcTest, RefreshConnectorsAssignsDistinctPortsWhenMstPathBlobIsZero) {
  constexpr uint32_t kEdpConnId = 100;
  constexpr uint32_t kDpRootConnId = 101;
  constexpr uint32_t kMstConn301Id = 301;
  constexpr uint32_t kMstConn302Id = 302;

  // Static native connectors claim port 0 (eDP-1) and port 1 (DP-1).
  InitStandardNativePorts(kEdpConnId, kDpRootConnId);
  fake_device->SetConnectorConfigCallback([](FakeDrmConnector& conn) {
    if (conn.GetId() == kMstConn301Id || conn.GetId() == kMstConn302Id) {
      conn.SetMstPath("");
    }
  });

  // Enumerate 302 before 301 in res->connectors to verify that when
  // GetMstPath() is empty for both, RefreshConnectors() assigns dynamic ports
  // (starting at port 2) in ascending connector-ID order (301 -> port 2,
  // 302 -> port 3) even though GetConnectors() retains resource-array insertion
  // order.
  fake_device->SetResourceConnectorIds(
      {kEdpConnId, kDpRootConnId, kMstConn302Id, kMstConn301Id});
  fake_device->RefreshConnectors();

  DrmConnector* mst_301 = FindConnectorById(kMstConn301Id);
  DrmConnector* mst_302 = FindConnectorById(kMstConn302Id);
  ASSERT_NE(mst_301, nullptr);
  ASSERT_NE(mst_302, nullptr);
  EXPECT_EQ(mst_301->GetIndexInResArray(), 2U);
  EXPECT_EQ(mst_302->GetIndexInResArray(), 3U);
}

TEST_F(DrmHwcTest, SetActiveConfigsBatchCommitIsBlocking) {
  auto primary_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60"),
       CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh120Hz, 0, "1080p120")},
      /*is_external=*/false);
  auto ext_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60"),
       CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh120Hz, 0, "1080p120")},
      /*is_external=*/true);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  ASSERT_TRUE(hwc.BindDisplay(ext_pipe));
  hwc.FinalizeDisplayBinding();

  ConfigId primary_config_id = 0;
  {
    auto get_primary_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_primary_display_result);
    const HwcDisplay& primary = get_primary_display_result->Get();
    primary_config_id = primary.GetDisplayConfigs()[1].id;
  }
  ASSERT_NE(primary_config_id, 0);

  ConfigId external_config_id = 0;
  {
    auto get_external_display_result = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_external_display_result);
    HwcDisplay& external = get_external_display_result->Get();
    EXPECT_EQ(external.SetPowerMode(HwcDisplay::PowerMode::kOn),
              HwcDisplay::Error::kNone);
    external_config_id = external.GetDisplayConfigs()[1].id;
  }
  ASSERT_NE(external_config_id, 0);

  auto* sink = fake_device->GetFakeAtomicCommitSink();
  sink->ClearHistory();

  EXPECT_EQ(hwc.SetActiveConfigs({{.display_id = kPrimaryDisplay,
                                   .config_id = primary_config_id,
                                   .seamless = false},
                                  {.display_id = 1,
                                   .config_id = external_config_id,
                                   .seamless = false}}),
            HwcDisplay::ConfigError::kNone);
  ASSERT_EQ(sink->GetCommitHistory().size(), 1U);
  ASSERT_EQ(sink->GetCommitHistory()[0].size(), 2U);
  EXPECT_TRUE(sink->GetCommitHistory()[0][0].blocking);
  EXPECT_TRUE(sink->GetCommitHistory()[0][1].blocking);
}

TEST_F(DrmHwcTest, SetActiveConfigsOnPoweredOffDisplayIssuesNoCommit) {
  auto primary_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60"),
       CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh120Hz, 0, "1080p120")},
      /*is_external=*/false);
  ASSERT_NE(primary_pipe, nullptr);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  ConfigId target_config = 0;
  {
    auto get_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    HwcDisplay& primary = get_display_result->Get();
    ASSERT_EQ(primary.GetDisplayConfigs().size(), 2U);
    target_config = primary.GetDisplayConfigs()[1].id;

    EXPECT_EQ(primary.SetPowerMode(HwcDisplay::PowerMode::kOff),
              HwcDisplay::Error::kNone);
    ASSERT_TRUE(primary.IsCommitDeferredUntilPowerOn());
  }
  ASSERT_NE(target_config, 0);

  auto* sink = fake_device->GetFakeAtomicCommitSink();
  sink->ClearHistory();

  EXPECT_EQ(hwc.SetActiveConfigs({{.display_id = kPrimaryDisplay,
                                   .config_id = target_config,
                                   .seamless = false}}),
            HwcDisplay::ConfigError::kNone);
  EXPECT_EQ(sink->GetExecuteCommitCount(), 0U);
  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const HwcDisplay& primary = get_display_result->Get();
    EXPECT_TRUE(primary.IsCommitDeferredUntilPowerOn());
    EXPECT_FALSE(primary_pipe->atomic_state_manager->IsActive());
    ASSERT_NE(primary.GetCurrentConfig(), nullptr);
    EXPECT_EQ(primary.GetCurrentConfig()->id, target_config);
  }
}

TEST_F(DrmHwcTest, SetActiveConfigsOnPoweredOffDisplaySendsNoRefresh) {
  auto primary_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60"),
       CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh120Hz, 0, "1080p120")},
      /*is_external=*/false);
  ASSERT_NE(primary_pipe, nullptr);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  ConfigId target_config = 0;
  {
    auto get_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    HwcDisplay& primary = get_display_result->Get();
    ASSERT_EQ(primary.GetDisplayConfigs().size(), 2U);
    target_config = primary.GetDisplayConfigs()[1].id;

    EXPECT_EQ(primary.SetPowerMode(HwcDisplay::PowerMode::kOff),
              HwcDisplay::Error::kNone);
  }
  ASSERT_NE(target_config, 0);

  hwc.refresh_events.clear();

  EXPECT_EQ(hwc.SetActiveConfigs({{.display_id = kPrimaryDisplay,
                                   .config_id = target_config,
                                   .seamless = false}}),
            HwcDisplay::ConfigError::kNone);
  EXPECT_TRUE(hwc.refresh_events.empty());
}

TEST_F(DrmHwcTest, SetActiveConfigsMixedPowerBatchCommitsOnlyActiveDisplay) {
  auto primary_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60"),
       CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh120Hz, 0, "1080p120")},
      /*is_external=*/false);
  auto ext_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60"),
       CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh120Hz, 0, "1080p120")},
      /*is_external=*/true);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  ASSERT_TRUE(hwc.BindDisplay(ext_pipe));
  hwc.FinalizeDisplayBinding();

  ConfigId primary_config_id = 0;
  {
    auto get_primary_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_primary_display_result);
    HwcDisplay& primary = get_primary_display_result->Get();
    EXPECT_EQ(primary.SetPowerMode(HwcDisplay::PowerMode::kOff),
              HwcDisplay::Error::kNone);
    ASSERT_TRUE(primary.IsCommitDeferredUntilPowerOn());
    primary_config_id = primary.GetDisplayConfigs()[1].id;
  }

  ConfigId external_config_id = 0;
  {
    auto get_external_display_result = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_external_display_result);
    HwcDisplay& external = get_external_display_result->Get();
    EXPECT_EQ(external.SetPowerMode(HwcDisplay::PowerMode::kOn),
              HwcDisplay::Error::kNone);
    external_config_id = external.GetDisplayConfigs()[1].id;
  }

  auto* sink = fake_device->GetFakeAtomicCommitSink();
  sink->ClearHistory();

  EXPECT_EQ(hwc.SetActiveConfigs({{.display_id = kPrimaryDisplay,
                                   .config_id = primary_config_id,
                                   .seamless = false},
                                  {.display_id = 1,
                                   .config_id = external_config_id,
                                   .seamless = false}}),
            HwcDisplay::ConfigError::kNone);
  ASSERT_EQ(sink->GetCommitHistory().size(), 1U);
  EXPECT_EQ(sink->GetCommitHistory()[0].size(), 1U);
  {
    auto get_primary_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_primary_display_result);
    const HwcDisplay& primary = get_primary_display_result->Get();
    EXPECT_TRUE(primary.IsCommitDeferredUntilPowerOn());
  }
  EXPECT_FALSE(primary_pipe->atomic_state_manager->IsActive());
  EXPECT_TRUE(ext_pipe->atomic_state_manager->IsActive());
}

TEST_F(DrmHwcTest, SetActiveConfigsBatchWithHeadlessDisplaySucceeds) {
  auto primary_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60")},
      /*is_external=*/false);
  auto ext_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60"),
       CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh120Hz, 0, "1080p120")},
      /*is_external=*/true);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  ASSERT_TRUE(hwc.BindDisplay(ext_pipe));
  hwc.FinalizeDisplayBinding();

  ConfigId headless_primary_config_id = 0;
  {
    auto get_primary_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_primary_display_result);
    HwcDisplay& headless_primary = get_primary_display_result->Get();
    ASSERT_TRUE(headless_primary.SetPipeline(nullptr));
    ASSERT_TRUE(headless_primary.IsInHeadlessMode());
    headless_primary_config_id = headless_primary.GetDisplayConfigs()[0].id;
  }
  ASSERT_NE(headless_primary_config_id, 0);

  ConfigId external_config_id = 0;
  {
    auto get_external_display_result = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_external_display_result);
    HwcDisplay& external = get_external_display_result->Get();
    EXPECT_EQ(external.SetPowerMode(HwcDisplay::PowerMode::kOn),
              HwcDisplay::Error::kNone);
    external_config_id = external.GetDisplayConfigs()[1].id;
  }
  ASSERT_NE(external_config_id, 0);

  EXPECT_EQ(hwc.SetActiveConfigs({{.display_id = kPrimaryDisplay,
                                   .config_id = headless_primary_config_id,
                                   .seamless = false},
                                  {.display_id = 1,
                                   .config_id = external_config_id,
                                   .seamless = false}}),
            HwcDisplay::ConfigError::kNone);
  {
    auto get_external_display_result = hwc.GetConstDisplay(1);
    ASSERT_TRUE(get_external_display_result);
    const HwcDisplay& external = get_external_display_result->Get();
    ASSERT_NE(external.GetCurrentConfig(), nullptr);
    EXPECT_EQ(external.GetCurrentConfig()->id,
              external.GetDisplayConfigs()[1].id);
  }
}

TEST_F(DrmHwcTest,
       SetActiveConfigsSeamlessOnPoweredOffDisplayReturnsSeamlessNotAllowed) {
  auto primary_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60"),
       CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh120Hz, 0, "1080p120")},
      /*is_external=*/false);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  ConfigId initial_config = 0;
  ConfigId second_config = 0;
  {
    auto get_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    HwcDisplay& primary = get_display_result->Get();
    initial_config = primary.GetDisplayConfigs()[0].id;
    second_config = primary.GetDisplayConfigs()[1].id;
    EXPECT_EQ(primary.SetPowerMode(HwcDisplay::PowerMode::kOff),
              HwcDisplay::Error::kNone);
  }
  ASSERT_NE(initial_config, 0);
  ASSERT_NE(second_config, 0);

  auto* sink = fake_device->GetFakeAtomicCommitSink();
  sink->ClearHistory();

  EXPECT_EQ(hwc.SetActiveConfigs({{.display_id = kPrimaryDisplay,
                                   .config_id = second_config,
                                   .seamless = true}}),
            HwcDisplay::ConfigError::kSeamlessNotAllowed);
  EXPECT_EQ(sink->GetExecuteCommitCount(), 0U);
  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const HwcDisplay& primary = get_display_result->Get();
    ASSERT_NE(primary.GetCurrentConfig(), nullptr);
    EXPECT_EQ(primary.GetCurrentConfig()->id, initial_config);
  }
}

TEST_F(DrmHwcTest,
       SetActiveConfigsFailedBatchCommitDoesNotStagePoweredOffDisplay) {
  auto primary_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60"),
       CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh120Hz, 0, "1080p120")},
      /*is_external=*/false);
  auto ext_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60"),
       CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh120Hz, 0, "1080p120")},
      /*is_external=*/true);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  ASSERT_TRUE(hwc.BindDisplay(ext_pipe));
  hwc.FinalizeDisplayBinding();

  ConfigId initial_primary_config = 0;
  ConfigId primary_config = 0;
  {
    auto get_primary_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_primary_display_result);
    HwcDisplay& primary = get_primary_display_result->Get();
    EXPECT_EQ(primary.SetPowerMode(HwcDisplay::PowerMode::kOff),
              HwcDisplay::Error::kNone);
    initial_primary_config = primary.GetDisplayConfigs()[0].id;
    primary_config = primary.GetDisplayConfigs()[1].id;
  }
  ASSERT_NE(initial_primary_config, 0);
  ASSERT_NE(primary_config, 0);

  ConfigId external_config_id = 0;
  {
    auto get_external_display_result = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_external_display_result);
    HwcDisplay& external = get_external_display_result->Get();
    EXPECT_EQ(external.SetPowerMode(HwcDisplay::PowerMode::kOn),
              HwcDisplay::Error::kNone);
    external_config_id = external.GetDisplayConfigs()[1].id;
  }
  ASSERT_NE(external_config_id, 0);

  fake_device->GetFakeAtomicCommitSink()->SetNextExecuteStatus(
      CommitStatus::Failure(-EINVAL));
  EXPECT_EQ(hwc.SetActiveConfigs({{.display_id = kPrimaryDisplay,
                                   .config_id = primary_config,
                                   .seamless = false},
                                  {.display_id = 1,
                                   .config_id = external_config_id,
                                   .seamless = false}}),
            HwcDisplay::ConfigError::kConfigFailed);
  {
    auto get_primary_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_primary_display_result);
    const HwcDisplay& primary = get_primary_display_result->Get();
    ASSERT_NE(primary.GetCurrentConfig(), nullptr);
    EXPECT_EQ(primary.GetCurrentConfig()->id, initial_primary_config);
  }
}

TEST_F(
    DrmHwcTest,
    SetActiveConfigsBatchSeamlessDuringLinkRecoveryReturnsSeamlessNotAllowed) {
  auto primary_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60"),
       CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh120Hz, 0, "1080p120")},
      /*is_external=*/false);
  auto ext_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60")},
      /*is_external=*/true);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  ASSERT_TRUE(hwc.BindDisplay(ext_pipe));
  hwc.FinalizeDisplayBinding();

  {
    auto get_primary_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_primary_display_result);
    HwcDisplay& primary = get_primary_display_result->Get();
    EXPECT_EQ(primary.SetPowerMode(HwcDisplay::PowerMode::kOn),
              HwcDisplay::Error::kNone);
  }

  ConfigId external_config_id = 0;
  {
    auto get_external_display_result = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_external_display_result);
    HwcDisplay& external = get_external_display_result->Get();
    EXPECT_EQ(external.SetPowerMode(HwcDisplay::PowerMode::kOn),
              HwcDisplay::Error::kNone);
    external_config_id = external.GetDisplayConfigs()[0].id;
  }
  ASSERT_NE(external_config_id, 0);

  ConfigId primary_config_id = 0;
  {
    auto get_primary_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_primary_display_result);
    HwcDisplay& primary = get_primary_display_result->Get();
    ASSERT_TRUE(primary.OnLinkTrainingFailed());
    primary_config_id = primary.GetDisplayConfigs()[1].id;
  }
  ASSERT_NE(primary_config_id, 0);

  auto* sink = fake_device->GetFakeAtomicCommitSink();
  sink->ClearHistory();

  EXPECT_EQ(hwc.SetActiveConfigs({{.display_id = kPrimaryDisplay,
                                   .config_id = primary_config_id,
                                   .seamless = true},
                                  {.display_id = 1,
                                   .config_id = external_config_id,
                                   .seamless = false}}),
            HwcDisplay::ConfigError::kSeamlessNotAllowed);
  EXPECT_EQ(sink->GetExecuteCommitCount(), 0U);
}

TEST_F(DrmHwcTest,
       SetActiveConfigsSingleHeadlessDisplayAppliesImmediatelyWithoutQueueing) {
  auto primary_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60"),
       CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh120Hz, 0, "1080p120")},
      /*is_external=*/false);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  ConfigId target_config_id = 0;
  {
    auto get_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    HwcDisplay& primary = get_display_result->Get();
    ASSERT_TRUE(primary.SetPipeline(nullptr));
    ASSERT_TRUE(primary.IsInHeadlessMode());
    target_config_id = primary.GetDisplayConfigs()[0].id;
  }
  ASSERT_NE(target_config_id, 0);

  EXPECT_EQ(hwc.SetActiveConfigs({{.display_id = kPrimaryDisplay,
                                   .config_id = target_config_id,
                                   .seamless = false}}),
            HwcDisplay::ConfigError::kNone);
  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const HwcDisplay& primary = get_display_result->Get();
    EXPECT_FALSE(primary.IsVsyncTimestampTrackingEnabled());
    ASSERT_NE(primary.GetCurrentConfig(), nullptr);
    EXPECT_EQ(primary.GetCurrentConfig()->id, target_config_id);
  }
}

TEST_F(DrmHwcTest,
       SetActiveConfigsSingleActiveDisplayFailedModesetPreservesStagedConfig) {
  constexpr uint16_t kHdWidth = 1280;
  constexpr uint16_t kHdHeight = 720;
  fake_device->GetFakeAtomicCommitSink()->SetTestCommitHook(
      [](const auto& args) -> CommitStatus {
        for (const auto& [_, commit_args] : args) {
          if (commit_args.seamless && commit_args.display_mode.has_value() &&
              commit_args.display_mode->GetRawMode().hdisplay !=
                  kFakeDefaultModeWidth) {
            return CommitStatus::Failure(-EINVAL);
          }
        }
        return CommitStatus::Success();
      });
  auto primary_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60"),
       CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh120Hz, 0, "1080p120"),
       CreateFakeDrmMode(kHdWidth, kHdHeight, kTestRefresh60Hz, 0, "720p60")},
      /*is_external=*/false);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  ConfigId config_120 = 0;
  ConfigId config_720 = 0;
  {
    auto get_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    HwcDisplay& primary = get_display_result->Get();
    ASSERT_EQ(primary.GetDisplayConfigs().size(), 3U);
    config_120 = primary.GetDisplayConfigs()[1].id;
    config_720 = primary.GetDisplayConfigs()[2].id;

    QueuedConfigTiming timing{};
    ASSERT_EQ(primary.QueueConfig(config_120, /*desired_time=*/0, &timing),
              HwcDisplay::ConfigError::kNone);
    ASSERT_NE(primary.GetLastRequestedConfig(), nullptr);
    ASSERT_EQ(primary.GetLastRequestedConfig()->id, config_120);
  }
  ASSERT_NE(config_120, 0);
  ASSERT_NE(config_720, 0);

  fake_device->GetFakeAtomicCommitSink()->SetNextExecuteStatus(
      CommitStatus::Failure(-EINVAL));
  EXPECT_EQ(hwc.SetActiveConfigs({{.display_id = kPrimaryDisplay,
                                   .config_id = config_720,
                                   .seamless = false}}),
            HwcDisplay::ConfigError::kConfigFailed);
  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    const HwcDisplay& primary = get_display_result->Get();
    ASSERT_NE(primary.GetLastRequestedConfig(), nullptr);
    EXPECT_EQ(primary.GetLastRequestedConfig()->id, config_120);
  }
}

TEST_F(DrmHwcTest, ResetConnectorsAndCrtcsClearsCrtcColorProperties) {
  const ScopedTestProperty
      skip_prop("vendor.hwc.drm.skip_internal_display_reset", "false");
  ASSERT_NE(fake_device->AddPipelineResources(/*is_external=*/false), nullptr);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
  auto* fake_crtc = static_cast<FakeDrmCrtc*>(
      fake_device->GetCrtcs().front().get());
  ASSERT_NE(fake_crtc, nullptr);
  constexpr uint64_t kLutSize = 256;
  fake_crtc->SetGammaLutProperties(kLutSize, kFakeBlobBaseId);
  fake_crtc->SetDegammaLutProperty(kFakeBlobBaseId);
  fake_crtc->SetCtmProperty(kFakeBlobBaseId);

  fake_device->ResetConnectorsAndCrtcs();

  EXPECT_EQ(fake_device->GetLastResetReqPropertyValue(fake_crtc->GetId(),
                                                      kFakeCrtcGammaLutPropId),
            0U);
  EXPECT_EQ(fake_device
                ->GetLastResetReqPropertyValue(fake_crtc->GetId(),
                                               kFakeCrtcDegammaLutPropId),
            0U);
  EXPECT_EQ(fake_device->GetLastResetReqPropertyValue(fake_crtc->GetId(),
                                                      kFakeCrtcCtmPropId),
            0U);
}

TEST_F(DrmHwcTest,
       ResetConnectorsAndCrtcsRefreshesDriverOverriddenContentProtection) {
  auto* ext_conn = fake_device->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(ext_conn, nullptr);
  ext_conn->SetContentProtectionPropertyValue(
      DRM_MODE_CONTENT_PROTECTION_ENABLED);
  fake_device->SetResetCommitHook([&]() {
    fake_device
        ->RegisterFakeObjectProperty(ext_conn->GetId(), "Content Protection",
                                     kFakeContentProtectionPropId,
                                     DRM_MODE_PROP_ENUM,
                                     DRM_MODE_CONTENT_PROTECTION_DESIRED);
  });

  fake_device->ResetConnectorsAndCrtcs();

  EXPECT_EQ(fake_device
                ->GetLastResetReqPropertyValue(ext_conn->GetId(),
                                               kFakeContentProtectionPropId),
            uint64_t{DRM_MODE_CONTENT_PROTECTION_UNDESIRED});
  EXPECT_EQ(ext_conn->GetContentProtectionProperty().GetValue(),
            uint64_t{DRM_MODE_CONTENT_PROTECTION_DESIRED});
}

TEST_F(DrmHwcTest, ResetConnectorsAndCrtcsResetsConnectorColorspace) {
  constexpr uint64_t kBt2020RgbVal = 9;
  auto* ext_conn = fake_device->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(ext_conn, nullptr);
  ext_conn->SetColorspacePropertySupported(true, kBt2020RgbVal);

  fake_device->ResetConnectorsAndCrtcs();

  EXPECT_EQ(fake_device->GetLastResetReqPropertyValue(ext_conn->GetId(),
                                                      kFakeColorspacePropId),
            0U);
}

TEST_F(DrmHwcTest, ResetConnectorsAndCrtcsResetsIgnoredConnectorColorspace) {
  constexpr uint64_t kBt2020RgbVal = 9;
  constexpr uint32_t kIgnoredConnectorId = kFakeConnectorBaseId + 10;
  auto ignored_conn = std::make_unique<FakeDrmConnector>(fake_device.get(),
                                                         /*encoder_id=*/0,
                                                         /*is_external=*/true,
                                                         /*width=*/0,
                                                         /*height=*/0,
                                                         kIgnoredConnectorId);
  auto* ignored_ptr = ignored_conn.get();
  ignored_ptr->SetColorspacePropertySupported(true, kBt2020RgbVal);
  fake_device->AddIgnoredConnector(std::move(ignored_conn));

  fake_device->ResetConnectorsAndCrtcs();

  EXPECT_EQ(fake_device->GetLastResetReqPropertyValue(ignored_ptr->GetId(),
                                                      kFakeColorspacePropId),
            0U);
}

TEST_F(DrmHwcTest,
       ResetConnectorsAndCrtcsSkipsInternalCrtcWhenPropertyEnabled) {
  constexpr uint64_t kBt2020RgbVal = 9;
  const ScopedTestProperty
      skip_prop("vendor.hwc.drm.skip_internal_display_reset", "true");
  auto* int_conn = fake_device->AddPipelineResources(/*is_external=*/false);
  ASSERT_NE(int_conn, nullptr);
  int_conn->SetColorspacePropertySupported(true, kBt2020RgbVal);
  auto* fake_crtc = fake_device->GetCrtcs().front().get();
  ASSERT_NE(fake_crtc, nullptr);
  InitFakeDrmProperty(int_conn->GetCrtcIdProperty(), int_conn->GetId(),
                      kFakeConnectorCrtcPropId, "CRTC_ID", DRM_MODE_PROP_OBJECT,
                      fake_crtc->GetId());

  fake_device->ResetConnectorsAndCrtcs();

  EXPECT_FALSE(fake_device
                   ->GetLastResetReqPropertyValue(fake_crtc->GetId(),
                                                  kFakeCrtcActivePropId)
                   .has_value());
  EXPECT_FALSE(fake_device
                   ->GetLastResetReqPropertyValue(int_conn->GetId(),
                                                  kFakeColorspacePropId)
                   .has_value());
  EXPECT_EQ(int_conn->GetCrtcIdProperty().GetValue(),
            uint64_t{fake_crtc->GetId()});
}

TEST_F(DrmHwcTest, DeinitDisplaysClearsDisplayMapOnTeardown) {
  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  auto external_pipe = CreatePipeline(/*is_external=*/true);
  ASSERT_NE(primary_pipe, nullptr);
  ASSERT_NE(external_pipe, nullptr);
  EXPECT_TRUE(hwc.BindDisplay(primary_pipe));
  EXPECT_TRUE(hwc.BindDisplay(external_pipe));
  hwc.FinalizeDisplayBinding();
  ASSERT_EQ(hwc.GetDisplayHandles().size(), 2U);

  hwc.DeinitDisplays();
  EXPECT_TRUE(hwc.GetDisplayHandles().empty());
  hwc.FlushHotplugEvents();
  EXPECT_TRUE(hwc.hotplug_events.empty());
}

TEST_F(DrmHwcTest, ResourceManagerReinitRebindsAllConnectedDisplays) {
  const ScopedTestProperty device_prop("vendor.hwc.drm.device",
                                       "/nonexistent_drm_device");
  auto* int_conn = fake_device->AddPipelineResources(/*is_external=*/false);
  auto* ext_conn = fake_device->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(int_conn, nullptr);
  ASSERT_NE(ext_conn, nullptr);
  fake_device->SetResourceConnectorIds({int_conn->GetId(), ext_conn->GetId()});

  AddDeviceToResMan(std::move(fake_device));
  InitResManForTest();
  EXPECT_TRUE(hwc.GetConstDisplay(kPrimaryDisplay));
  EXPECT_TRUE(hwc.GetConstDisplay(1));

  DeInitResManForTest();
  EXPECT_TRUE(hwc.GetDisplayHandles().empty());

  auto reinit_dev = std::make_unique<FakeDrmDevice>(&hwc.GetResMan());
  reinit_dev->GetFakeAtomicCommitSink()->SetDriveStateManager(true);
  auto* reinit_int = reinit_dev->AddPipelineResources(/*is_external=*/false);
  auto* reinit_ext = reinit_dev->AddPipelineResources(/*is_external=*/true);
  reinit_dev->SetResourceConnectorIds(
      {reinit_int->GetId(), reinit_ext->GetId()});
  AddDeviceToResMan(std::move(reinit_dev));
  InitResManForTest();

  EXPECT_TRUE(hwc.GetConstDisplay(kPrimaryDisplay));
  EXPECT_TRUE(hwc.GetConstDisplay(1));
  DeInitResManForTest();
}

TEST_F(DrmHwcTest, DeInitTearsDownVirtualDisplayBeforeDestroyingDrmDevice) {
  const ScopedTestProperty device_prop("vendor.hwc.drm.device",
                                       "/nonexistent_drm_device");
  auto* int_conn = fake_device->AddPipelineResources(/*is_external=*/false);
  ASSERT_NE(int_conn, nullptr);
  AddFakeWritebackPipelineResources();
  fake_device->SetResourceConnectorIds({int_conn->GetId()});

  size_t teardown_commits = 0;
  fake_device->GetFakeAtomicCommitSink()->SetExecuteCommitHook(
      [&teardown_commits](
          const std::vector<std::pair<AtomicStateManager*, AtomicCommitArgs>>&
              args) {
        std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>> results;
        for (const auto& [manager, commit_args] : args) {
          if (commit_args.teardown) {
            ++teardown_commits;
          }
          results.emplace_back(manager, AtomicCommitResult{});
        }
        return CommitStatusOr<
            std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>>>(
            results);
      });

  AddDeviceToResMan(std::move(fake_device));
  InitResManForTest();
  auto virt_handle = hwc.CreateVirtualDisplay(kFakeDefaultModeWidth,
                                              kFakeDefaultModeHeight);
  ASSERT_TRUE(virt_handle.has_value());
  EXPECT_TRUE(hwc.GetConstDisplay(virt_handle.value_or(0)));

  DeInitResManForTest();
  EXPECT_TRUE(hwc.GetDisplayHandles().empty());
  EXPECT_EQ(teardown_commits, 2U);
}

TEST_F(DrmHwcTest, BackendHotplugDispatchedDuringInitBindsDisplay) {
  const ScopedTestProperty device_prop("vendor.hwc.drm.device",
                                       "/nonexistent_drm_device");
  class InlineInitHotplugBackend : public BackendHotplugTestBackend {
   public:
    InlineInitHotplugBackend(DrmDevice& drm, uint32_t conn_id)
        : BackendHotplugTestBackend(drm), conn_id_(conn_id) {
    }
    void SetHotplugHandler(HotplugHandler handler) override {
      BackendHotplugTestBackend::SetHotplugHandler(std::move(handler));
      if (conn_id_ != 0) {
        const uint32_t id = conn_id_;
        conn_id_ = 0;
        TriggerHotplug(id, /*connected=*/true);
      }
    }

   private:
    uint32_t conn_id_;
  };

  auto* int_conn = fake_device->AddPipelineResources(/*is_external=*/false);
  ASSERT_NE(int_conn, nullptr);
  fake_device->SetResourceConnectorIds({int_conn->GetId()});
  fake_device->SetBackend(
      std::make_unique<InlineInitHotplugBackend>(*fake_device,
                                                 int_conn->GetId()));

  AddDeviceToResMan(std::move(fake_device));
  InitResManForTest();
  {
    auto get_display_result = hwc.GetConstDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    EXPECT_FALSE(get_display_result->Get().IsInHeadlessMode());
  }
  DeInitResManForTest();
}

TEST(ClientDestroySyncTest,
     ReturnsFalseWhenActiveClientRemainsHeldPastGracePeriod) {
  auto sync = std::make_shared<ClientDestroySync>();
  sync->client_alive = true;
  constexpr auto kShortTimeout = std::chrono::milliseconds(10);

  std::unique_lock lock(sync->mutex);
  EXPECT_FALSE(sync->WaitForDestroyedLocked(
      lock, []() { return false; }, kShortTimeout, kShortTimeout));
}

TEST(ClientDestroySyncTest, WaitsUntilNotifyClientDestroyedCompletes) {
  auto sync = std::make_shared<ClientDestroySync>();
  sync->client_alive = true;
  constexpr auto kGraceTimeout = std::chrono::milliseconds(10);
  constexpr auto kDestroyTimeout = std::chrono::milliseconds(1000);

  std::thread notifier([sync]() {
    constexpr int kNotifyDelayMs = 20;
    std::this_thread::sleep_for(std::chrono::milliseconds(kNotifyDelayMs));
    ClientDestroySync::NotifyClientDestroyed(sync);
  });

  std::unique_lock lock(sync->mutex);
  EXPECT_TRUE(sync->WaitForDestroyedLocked(
      lock, []() { return true; }, kGraceTimeout, kDestroyTimeout));
  EXPECT_FALSE(sync->client_alive);
  lock.unlock();
  notifier.join();
}

TEST(ClientDestroySyncTest,
     WaitsForClientExpirationWithinGracePeriodThenDestroyed) {
  auto sync = std::make_shared<ClientDestroySync>();
  sync->client_alive = true;
  std::atomic<bool> expired{false};
  constexpr auto kGraceTimeout = std::chrono::milliseconds(200);
  constexpr auto kDestroyTimeout = std::chrono::milliseconds(1000);

  std::thread notifier([sync, &expired]() {
    constexpr int kExpireDelayMs = 20;
    std::this_thread::sleep_for(std::chrono::milliseconds(kExpireDelayMs));
    expired.store(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(kExpireDelayMs));
    ClientDestroySync::NotifyClientDestroyed(sync);
  });

  std::unique_lock lock(sync->mutex);
  EXPECT_TRUE(sync->WaitForDestroyedLocked(
      lock, [&expired]() { return expired.load(); }, kGraceTimeout,
      kDestroyTimeout));
  EXPECT_FALSE(sync->client_alive);
  lock.unlock();
  notifier.join();
}

TEST(ClientDestroySyncTest,
     ReturnsFalseWhenDestroyTimeoutExpiresWhileClientAlive) {
  auto sync = std::make_shared<ClientDestroySync>();
  sync->client_alive = true;
  constexpr auto kShortTimeout = std::chrono::milliseconds(10);

  std::unique_lock lock(sync->mutex);
  EXPECT_FALSE(sync->WaitForDestroyedLocked(
      lock, []() { return true; }, kShortTimeout, kShortTimeout));
}

TEST_F(DrmHwcTest, FirstClientAttachPreservesInitialLinkTrainingFailureOrder) {
  const ScopedTestProperty device_prop("vendor.hwc.drm.device",
                                       "/nonexistent_drm_device");
  auto* int_conn = fake_device->AddPipelineResources(/*is_external=*/false);
  ASSERT_NE(int_conn, nullptr);
  fake_device->SetResourceConnectorIds({int_conn->GetId()});

  AddDeviceToResMan(std::move(fake_device));
  InitResManForTest();
  hwc.ScheduleHotplugEvent(kPrimaryDisplay,
                           DrmHwc::DisplayStatus::kLinkTrainingFailed);

  EXPECT_FALSE(hwc.AttachClient());
  hwc.FlushHotplugEvents();

  ASSERT_EQ(hwc.hotplug_events.size(), 2U);
  EXPECT_EQ(hwc.hotplug_events[0],
            std::make_pair(DisplayHandle{kPrimaryDisplay},
                           DrmHwc::DisplayStatus::kConnected));
  EXPECT_EQ(hwc.hotplug_events[1],
            std::make_pair(DisplayHandle{kPrimaryDisplay},
                           DrmHwc::DisplayStatus::kLinkTrainingFailed));
  DeInitResManForTest();
}

TEST_F(DrmHwcTest, UnregisteredClientDetachPreservesInitialBootHotplugOrder) {
  const ScopedTestProperty device_prop("vendor.hwc.drm.device",
                                       "/nonexistent_drm_device");
  auto* int_conn = fake_device->AddPipelineResources(/*is_external=*/false);
  ASSERT_NE(int_conn, nullptr);
  fake_device->SetResourceConnectorIds({int_conn->GetId()});

  AddDeviceToResMan(std::move(fake_device));
  InitResManForTest();
  hwc.ScheduleHotplugEvent(kPrimaryDisplay,
                           DrmHwc::DisplayStatus::kLinkTrainingFailed);
  hwc.DetachClient(/*had_callback=*/false);

  EXPECT_FALSE(hwc.AttachClient());
  hwc.FlushHotplugEvents();

  ASSERT_EQ(hwc.hotplug_events.size(), 2U);
  EXPECT_EQ(hwc.hotplug_events[0],
            std::make_pair(DisplayHandle{kPrimaryDisplay},
                           DrmHwc::DisplayStatus::kConnected));
  EXPECT_EQ(hwc.hotplug_events[1],
            std::make_pair(DisplayHandle{kPrimaryDisplay},
                           DrmHwc::DisplayStatus::kLinkTrainingFailed));
  DeInitResManForTest();
}

TEST_F(DrmHwcTest, DetachClientDestroysVirtualDisplaysWithoutHotplugEvents) {
  const ScopedTestProperty device_prop("vendor.hwc.drm.device",
                                       "/nonexistent_drm_device");
  auto* int_conn = fake_device->AddPipelineResources(/*is_external=*/false);
  ASSERT_NE(int_conn, nullptr);
  AddFakeWritebackPipelineResources();
  fake_device->SetResourceConnectorIds({int_conn->GetId()});

  AddDeviceToResMan(std::move(fake_device));
  InitResManForTest();
  EXPECT_FALSE(hwc.AttachClient());
  hwc.FlushHotplugEvents();
  hwc.hotplug_events.clear();

  auto virt_handle = hwc.CreateVirtualDisplay(kFakeDefaultModeWidth,
                                              kFakeDefaultModeHeight);
  ASSERT_TRUE(virt_handle.has_value());
  hwc.DetachClient(/*had_callback=*/true);
  EXPECT_FALSE(hwc.GetConstDisplay(virt_handle.value_or(0)));

  EXPECT_TRUE(hwc.AttachClient());
  hwc.FlushHotplugEvents();
  ASSERT_EQ(hwc.hotplug_events.size(), 1U);
  EXPECT_EQ(hwc.hotplug_events[0],
            std::make_pair(DisplayHandle{kPrimaryDisplay},
                           DrmHwc::DisplayStatus::kConnected));
  DeInitResManForTest();
}

TEST_F(DrmHwcTest, DetachClientClearsPhysicalDisplayLayers) {
  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  auto external_pipe = CreatePipeline(/*is_external=*/true);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  ASSERT_TRUE(hwc.BindDisplay(external_pipe));
  hwc.FinalizeDisplayBinding();

  {
    auto get_primary_display = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_primary_display);
    ASSERT_TRUE(get_primary_display->Get().CreateLayer(1));
  }
  {
    auto get_external_display = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_external_display);
    ASSERT_TRUE(get_external_display->Get().CreateLayer(1));
  }

  hwc.DetachClient(/*had_callback=*/true);

  {
    auto get_primary_display = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_primary_display);
    EXPECT_TRUE(get_primary_display->Get().layers().empty());
  }
  {
    auto get_external_display = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_external_display);
    EXPECT_TRUE(get_external_display->Get().layers().empty());
  }
}

TEST_F(DrmHwcTest, DetachClientResetsClientInitiatedHdcp) {
  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
  auto* int_conn = static_cast<FakeDrmConnector*>(
      primary_pipe->connector->Get());
  int_conn->SetContentProtectionPropertySupported(true);
  int_conn->SetHdcpContentTypePropertySupported(true);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  {
    auto get_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    auto& primary = get_display_result->Get();
    ASSERT_TRUE(primary.StartHdcp());
    ASSERT_EQ(primary.GetHdcpController()->GetHdcpState(),
              HdcpController::HdcpState::kDesired);
  }

  hwc.DetachClient(/*had_callback=*/true);

  {
    auto get_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    ASSERT_EQ(get_display_result->Get().GetHdcpController()->GetHdcpState(),
              HdcpController::HdcpState::kUndesired);
  }
}

TEST_F(DrmHwcTest, ReplayHotplugHdcpStatusNotifiesReattachedClient) {
  const ScopedTestProperty device_prop("vendor.hwc.drm.device",
                                       "/nonexistent_drm_device");
  const ScopedTestProperty
      enable_hdcp_prop("vendor.hwc.drm.enable_hdcp_on_hotplug", "1");
  ReloadPropertiesForTest();
  auto* int_conn = fake_device->AddPipelineResources(/*is_external=*/false);
  auto* ext_conn = fake_device->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(int_conn, nullptr);
  ASSERT_NE(ext_conn, nullptr);
  ext_conn->SetContentProtectionPropertySupported(true);
  ext_conn->SetHdcpContentTypePropertySupported(true);
  ext_conn->SetContentProtectionEnabled(true);
  fake_device->SetResourceConnectorIds({int_conn->GetId(), ext_conn->GetId()});

  AddDeviceToResMan(std::move(fake_device));
  InitResManForTest();
  {
    auto get_display_result = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_display_result);
    auto& external = get_display_result->Get();

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
    auto* hdcp = const_cast<HdcpController*>(external.GetHdcpController());
    ASSERT_NE(hdcp, nullptr);
    hdcp->Requested();
    ASSERT_TRUE(hwc.WaitForHdcpEventCount(1U));
    ASSERT_EQ(hdcp->GetHdcpState(), HdcpController::HdcpState::kEnabled);
  }

  hwc.DetachClient(/*had_callback=*/true);
  hwc.ClearHdcpEvents();
  EXPECT_TRUE(hwc.AttachClient());
  hwc.FlushHotplugEvents();
  hwc.ReplayHotplugHdcpStatus();

  ASSERT_EQ(hwc.hdcp_events.size(), 1U);
  EXPECT_EQ(hwc.hdcp_events[0],
            std::make_pair(DisplayHandle{1}, std::optional<HdcpContentType>{
                                                 HdcpContentType::kType1}));
  DeInitResManForTest();
}

TEST_F(DrmHwcTest, ReplayHotplugHdcpStatusTriggersRefreshDuringRetry) {
  const ScopedTestProperty device_prop("vendor.hwc.drm.device",
                                       "/nonexistent_drm_device");
  const ScopedTestProperty
      enable_hdcp_prop("vendor.hwc.drm.enable_hdcp_on_hotplug", "1");
  ReloadPropertiesForTest();
  auto* int_conn = fake_device->AddPipelineResources(/*is_external=*/false);
  auto* ext_conn = fake_device->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(int_conn, nullptr);
  ASSERT_NE(ext_conn, nullptr);
  ext_conn->SetContentProtectionPropertySupported(true);
  ext_conn->SetHdcpContentTypePropertySupported(true);
  ext_conn->SetContentProtectionEnabled(false);
  fake_device->SetResourceConnectorIds({int_conn->GetId(), ext_conn->GetId()});

  AddDeviceToResMan(std::move(fake_device));
  InitResManForTest();
  {
    auto get_display_result = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_display_result);
    auto& external = get_display_result->Get();

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
    auto* hdcp = const_cast<HdcpController*>(external.GetHdcpController());
    ASSERT_NE(hdcp, nullptr);
    hwc.ClearRefreshEvents();
    hdcp->Requested();
    hdcp->ExpireRequestTimeoutForTesting();
    ASSERT_TRUE(hwc.WaitForRefreshEventCount(1U));
    ASSERT_EQ(hdcp->GetHdcpState(), HdcpController::HdcpState::kRetry);
  }

  hwc.DetachClient(/*had_callback=*/true);
  hwc.ClearRefreshEvents();
  EXPECT_TRUE(hwc.AttachClient());
  hwc.FlushHotplugEvents();
  hwc.ReplayHotplugHdcpStatus();

  ASSERT_EQ(hwc.refresh_events.size(), 1U);
  EXPECT_EQ(hwc.refresh_events[0], DisplayHandle{1});
  DeInitResManForTest();
}

TEST_F(DrmHwcTest,
       ReattachClientReplaysPrimaryBeforeSecondaryWithPendingLinkFailure) {
  const ScopedTestProperty device_prop("vendor.hwc.drm.device",
                                       "/nonexistent_drm_device");
  auto* int_conn = fake_device->AddPipelineResources(/*is_external=*/false);
  auto* ext_conn = fake_device->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(int_conn, nullptr);
  ASSERT_NE(ext_conn, nullptr);
  fake_device->SetResourceConnectorIds({int_conn->GetId(), ext_conn->GetId()});

  AddDeviceToResMan(std::move(fake_device));
  InitResManForTest();
  EXPECT_FALSE(hwc.AttachClient());
  hwc.FlushHotplugEvents();
  hwc.hotplug_events.clear();

  hwc.DetachClient(/*had_callback=*/true);
  hwc.ScheduleHotplugEvent(DisplayHandle{1},
                           DrmHwc::DisplayStatus::kLinkTrainingFailed);

  EXPECT_TRUE(hwc.AttachClient());
  hwc.FlushHotplugEvents();

  ASSERT_EQ(hwc.hotplug_events.size(), 3U);
  EXPECT_EQ(hwc.hotplug_events[0],
            std::make_pair(DisplayHandle{kPrimaryDisplay},
                           DrmHwc::DisplayStatus::kConnected));
  EXPECT_EQ(hwc.hotplug_events[1],
            std::make_pair(DisplayHandle{1},
                           DrmHwc::DisplayStatus::kConnected));
  EXPECT_EQ(hwc.hotplug_events[2],
            std::make_pair(DisplayHandle{1},
                           DrmHwc::DisplayStatus::kLinkTrainingFailed));
  DeInitResManForTest();
}
namespace {

CommitStatusOr<std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>>>
DriveAllowedAtomicCommits(
    const std::vector<std::pair<AtomicStateManager*, AtomicCommitArgs>>& args) {
  std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>> results;
  results.reserve(args.size());
  for (const auto& [manager, commit_args] : args) {
    AtomicCommitArgs mutable_args = commit_args;
    if (manager == nullptr) {
      results.emplace_back(manager, AtomicCommitResult{});
      continue;
    }
    auto req = manager->GetAtomicModeReqForArgs(mutable_args);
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
    results.emplace_back(manager,
                         manager->FinishPendingRequest(mutable_args,
                                                       std::move(req)));
  }
  return CommitStatusOr<
      std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>>>(results);
}

}  // namespace

TEST_F(DrmHwcTest,
       SetActiveConfigsBatchFailsWhenSecondExternalInitExhaustedAllModes) {
  constexpr DisplayHandle kFirstExternal = 1;
  constexpr DisplayHandle kSecondExternal = 2;
  constexpr uint16_t kUhdWidth = 3840;
  constexpr uint16_t kUhdHeight = 2160;
  constexpr uint16_t kFhdWidth = 1920;
  constexpr uint16_t kFhdHeight = 1080;
  constexpr uint16_t k480Width = 854;
  constexpr uint16_t k480Height = 480;
  constexpr uint32_t kMaxMstWidthBudget = 4000;

  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  auto ext_pipe_a = CreatePipelineWithModes(
      {CreateFakeDrmMode(kUhdWidth, kUhdHeight, kTestRefresh60Hz,
                         DRM_MODE_TYPE_PREFERRED, "2160p60"),
       CreateFakeDrmMode(kFhdWidth, kFhdHeight, kTestRefresh60Hz, 0,
                         "1080p60")},
      /*is_external=*/true);
  auto ext_pipe_b = CreatePipelineWithModes(
      {CreateFakeDrmMode(kUhdWidth, kUhdHeight, kTestRefresh60Hz,
                         DRM_MODE_TYPE_PREFERRED, "2160p60"),
       CreateFakeDrmMode(kFhdWidth, kFhdHeight, kTestRefresh60Hz, 0, "1080p60"),
       CreateFakeDrmMode(k480Width, k480Height, kTestRefresh60Hz, 0, "480p60")},
      /*is_external=*/true);
  ASSERT_NE(primary_pipe, nullptr);
  ASSERT_NE(ext_pipe_a, nullptr);
  ASSERT_NE(ext_pipe_b, nullptr);

  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  ASSERT_TRUE(hwc.BindDisplay(ext_pipe_a));
  hwc.FinalizeDisplayBinding();

  using WidthMap = std::map<AtomicStateManager*, uint32_t>;
  auto active_ext_widths = std::make_shared<WidthMap>(WidthMap{
      {ext_pipe_a->atomic_state_manager.get(), kUhdWidth},
      {ext_pipe_b->atomic_state_manager.get(), 0},
  });
  auto* sink = fake_device->GetFakeAtomicCommitSink();
  sink->SetExecuteCommitHook(
      [active_ext_widths](
          const std::vector<std::pair<AtomicStateManager*, AtomicCommitArgs>>&
              args) {
        auto proposed_widths = *active_ext_widths;
        for (const auto& [manager, commit_args] : args) {
          if (proposed_widths.count(manager) == 0) {
            continue;
          }
          if (commit_args.power_mode == HwcDisplay::PowerMode::kOff) {
            proposed_widths[manager] = 0;
          } else if (commit_args.display_mode.has_value()) {
            proposed_widths[manager] = commit_args.display_mode->GetRawMode()
                                           .hdisplay;
          }
        }
        uint32_t total_width = 0;
        for (const auto& [manager, width] : proposed_widths) {
          (void)manager;
          total_width += width;
        }
        if (total_width > kMaxMstWidthBudget) {
          return CommitStatusOr<
              std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>>>(
              CommitStatus::Failure(-ENOSPC));
        }
        auto result = DriveAllowedAtomicCommits(args);
        if (result.IsSuccess()) {
          *active_ext_widths = std::move(proposed_widths);
        }
        return result;
      });

  // Display B exhausts all modes with -ENOSPC in Init() while Display A holds
  // 2160p60, leaving Display B registered with an inactive CRTC.
  ASSERT_TRUE(hwc.BindDisplay(ext_pipe_b));
  hwc.FinalizeDisplayBinding();
  EXPECT_FALSE(ext_pipe_b->atomic_state_manager->IsActive());

  ConfigId a_uhd_id = 0;
  {
    auto disp_a = hwc.GetConstDisplay(kFirstExternal);
    ASSERT_TRUE(disp_a.has_value());
    if (disp_a.has_value()) {
      const auto* cfg_a = disp_a->Get().GetCurrentConfig();
      ASSERT_NE(cfg_a, nullptr);
      a_uhd_id = cfg_a->id;
    }
  }
  std::optional<ConfigId> b_uhd_id;
  {
    auto disp_b = hwc.GetConstDisplay(kSecondExternal);
    ASSERT_TRUE(disp_b.has_value());
    if (disp_b.has_value()) {
      const auto* cfg_b = disp_b->Get().GetCurrentConfig();
      ASSERT_NE(cfg_b, nullptr);
      EXPECT_EQ(cfg_b->mode.GetRawMode().hdisplay, k480Width);
      EXPECT_EQ(cfg_b->mode.GetRawMode().vdisplay, k480Height);
      for (const auto& cfg : disp_b->Get().GetDisplayConfigs()) {
        if (cfg.mode.GetRawMode().hdisplay == kUhdWidth) {
          b_uhd_id = cfg.id;
          break;
        }
      }
    }
  }
  ASSERT_TRUE(b_uhd_id.has_value());

  sink->ClearHistory();
  if (b_uhd_id.has_value()) {
    EXPECT_EQ(hwc.SetActiveConfigs({{.display_id = kFirstExternal,
                                     .config_id = a_uhd_id,
                                     .seamless = false},
                                    {.display_id = kSecondExternal,
                                     .config_id = *b_uhd_id,
                                     .seamless = false}}),
              HwcDisplay::ConfigError::kConfigFailed);
  }
  ASSERT_FALSE(sink->GetCommitHistory().empty());
  EXPECT_EQ(sink->GetCommitHistory().back().size(), 2U);
  sink->SetExecuteCommitHook(nullptr);
}

TEST_F(DrmHwcTest, ConcurrentDumpStateAndStatsPullsWithDisplayMutations) {
  fake_device->GetFakeAtomicCommitSink()->SetDriveStateManager(true);
  auto primary_pipe = CreatePipelineWithModes(
      {CreateFakeDrmMode(kFakeDefaultModeWidth, kFakeDefaultModeHeight,
                         kTestRefresh60Hz, DRM_MODE_TYPE_PREFERRED, "1080p60")},
      /*is_external=*/false);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  BufferInfo bo{};
  bo.width = kFakeDefaultModeWidth;
  bo.height = kFakeDefaultModeHeight;
  bo.format = DRM_FORMAT_ARGB8888;
  bo.pitches[0] = kFakeDefaultModeWidth * kTestBytesPerPixel;
  bo.prime_fds[0] = 1;

  HwcLayer::LayerProperties client_props{};
  client_props.buffer = HwcLayer::Buffer{
      .bi = bo,
      .fb = std::make_shared<FakeFbIdHandle>(1),
      .fence = {},
  };
  client_props.display_frame = DstRectInfo{
      .i_rect = IRect{.left = 0,
                      .top = 0,
                      .right = static_cast<int32_t>(kFakeDefaultModeWidth),
                      .bottom = static_cast<int32_t>(kFakeDefaultModeHeight)}};
  client_props.source_crop = SrcRectInfo{
      .f_rect = FRect{.left = 0.0F,
                      .top = 0.0F,
                      .right = static_cast<float>(kFakeDefaultModeWidth),
                      .bottom = static_cast<float>(kFakeDefaultModeHeight)}};

  {
    const std::scoped_lock lock(hwc.GetResMan().GetMainLock());
    auto get_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    auto& primary = get_display_result->Get();

    primary.GetClientLayer().SetLayerProperties(client_props);
    (void)primary.ValidateStagedComposition();
    primary.AcceptValidatedComposition();
    SharedFd present_fence;
    std::vector<HwcDisplay::ReleaseFence> release_fences;
    (void)primary.PresentStagedComposition(std::nullopt, present_fence,
                                           release_fences);
  }
  ASSERT_FALSE(hwc.PullCompositionStats().empty());

  std::atomic<bool> stop{false};
  auto reader = [&]() {
    while (!stop) {
      (void)hwc.DumpState();
      (void)hwc.PullCompositionStats();
      (void)hwc.PullActiveDisplayCounts();
      (void)hwc.GetResMan().DumpBackends();
    }
  };

  constexpr int kNumReaderThreads = 4;
  std::vector<std::thread> readers;
  readers.reserve(kNumReaderThreads);
  for (int i = 0; i < kNumReaderThreads; ++i) {
    readers.emplace_back(reader);
  }

  constexpr int kNumIterations = 50;
  for (int i = 0; i < kNumIterations; ++i) {
    const std::scoped_lock lock(hwc.GetResMan().GetMainLock());
    auto get_display_result = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(get_display_result);
    auto& primary = get_display_result->Get();

    primary.SetPowerMode(HwcDisplay::PowerMode::kOff);
    primary.SetPowerMode(HwcDisplay::PowerMode::kOn);
    (void)primary.ValidateStagedComposition();
    primary.AcceptValidatedComposition();
    SharedFd iteration_fence;
    std::vector<HwcDisplay::ReleaseFence> iteration_release_fences;
    (void)primary.PresentStagedComposition(std::nullopt, iteration_fence,
                                           iteration_release_fences);
  }

  stop = true;
  for (auto& t : readers) {
    t.join();
  }

  std::string dump = hwc.DumpState();
  EXPECT_NE(dump.find("-- drm_hwcomposer --"), std::string::npos);
}

TEST_F(DrmHwcTest, ResourceManagerExposesPropertiesDuringDeviceCreation) {
  const ScopedTestProperty dev_prop("vendor.hwc.drm.device",
                                    "/tmp/nonexistent_drm_card");
  const ScopedTestProperty cp_prop("vendor.hwc.drm.enable_color_pipeline",
                                   "true");

  bool hook_called = false;
  SetDeviceFactoryHook(
      hwc.GetResMan(),
      [this, &hook_called](const std::string& /*path*/,
                           uint32_t index) -> std::unique_ptr<DrmDevice> {
        hook_called = true;
        EXPECT_TRUE(hwc.GetResMan().UseColorPipeline());
        auto dev = std::make_unique<FakeDrmDevice>(&hwc.GetResMan(), index);
        dev->GetFakeAtomicCommitSink()->SetDriveStateManager(true);
        auto res = dev->AddPipelineResourcesTyped({CreateFakeDrmMode()},
                                                  /*is_external=*/false);
        EXPECT_NE(res.primary_plane, nullptr);
        if (res.primary_plane != nullptr) {
          res.primary_plane->SetColorPipelinePropertySupported(true);
        }
        return dev;
      });

  InitResManForTest();
  SetDeviceFactoryHook(hwc.GetResMan(), nullptr);
  EXPECT_TRUE(hook_called);
  DeInitResManForTest();
}

TEST_F(DrmHwcTest, ConcurrentInitAndDeInit) {
  const ScopedTestProperty dev_prop("vendor.hwc.drm.device",
                                    "/tmp/nonexistent_drm_card");

  RecordingDrmHwc local_hwc;
  SetDeviceFactoryHook(local_hwc.GetResMan(),
                       [&local_hwc](const std::string& /*path*/, uint32_t index)
                           -> std::unique_ptr<DrmDevice> {
                         auto dev = std::make_unique<
                             FakeDrmDevice>(&local_hwc.GetResMan(), index);
                         dev->GetFakeAtomicCommitSink()->SetDriveStateManager(
                             true);
                         dev->AddPipelineResources(/*is_external=*/false);
                         constexpr uint32_t kDefaultWbConnId = 205;
                         dev->AddTypedConnector(kDefaultWbConnId,
                                                DRM_MODE_CONNECTOR_WRITEBACK, 1,
                                                /*is_external=*/true, 1);
                         return dev;
                       });

  std::atomic<bool> stop{false};
  auto reader = [&]() {
    while (!stop) {
      bool initialized = false;
      uint32_t wb_count = 0;
      {
        const std::scoped_lock lock(local_hwc.GetResMan().GetMainLock());
        initialized = local_hwc.GetResMan().IsInitialized();
        if (initialized) {
          wb_count = local_hwc.GetResMan().GetWritebackConnectorsCount();
          EXPECT_EQ(wb_count, 1U);
        }
      }

      auto dump = local_hwc.GetResMan().DumpBackends();
      if (dump.has_value()) {
        EXPECT_NE(dump.value().find("<start "), std::string::npos);
      }

      std::string hwc_dump = local_hwc.DumpState();
      EXPECT_NE(hwc_dump.find("-- drm_hwcomposer --"), std::string::npos);
    }
  };

  auto writer = [&]() {
    constexpr int kNumIterations = 50;
    for (int i = 0; i < kNumIterations; ++i) {
      local_hwc.GetResMan().Init();
      local_hwc.GetResMan().DeInit();
    }
  };

  constexpr int kNumReaderThreads = 4;
  std::vector<std::thread> readers;
  readers.reserve(kNumReaderThreads);
  for (int i = 0; i < kNumReaderThreads; ++i) {
    readers.emplace_back(reader);
  }

  std::thread writer_thread(writer);
  writer();
  writer_thread.join();

  stop = true;
  for (auto& t : readers) {
    t.join();
  }

  local_hwc.GetResMan().Init();
  EXPECT_TRUE(local_hwc.GetResMan().IsInitialized());
  {
    const std::scoped_lock lock(local_hwc.GetResMan().GetMainLock());
    EXPECT_EQ(local_hwc.GetResMan().GetWritebackConnectorsCount(), 1U);
  }
  local_hwc.GetResMan().DeInit();
  EXPECT_FALSE(local_hwc.GetResMan().IsInitialized());
}

TEST_F(DrmHwcTest,
       MstSiblingHotplugInvalidatesHdcpType1CacheOnSamePhysicalPort) {
  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  auto mst_b_pipe = CreatePipeline(/*is_external=*/true);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
  auto* mst_b_conn = static_cast<FakeDrmConnector*>(
      mst_b_pipe->connector->Get());
  mst_b_conn->SetMstPath("mst:95-1");
  mst_b_conn->SetContentProtectionPropertySupported(true);
  mst_b_conn->SetHdcpContentTypePropertySupported(true);
  ASSERT_TRUE(hwc.BindDisplay(mst_b_pipe));
  hwc.FinalizeDisplayBinding();

  auto mst_c_pipe = CreatePipeline(/*is_external=*/true);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
  auto* mst_c_conn = static_cast<FakeDrmConnector*>(
      mst_c_pipe->connector->Get());
  mst_c_conn->SetMstPath("mst:96-1");
  mst_c_conn->SetContentProtectionPropertySupported(true);
  mst_c_conn->SetHdcpContentTypePropertySupported(true);
  ASSERT_TRUE(hwc.BindDisplay(mst_c_pipe));
  hwc.FinalizeDisplayBinding();

  auto* sink = fake_device->GetFakeAtomicCommitSink();
  // Set power mode and create a layer for each display.
  {
    auto get_mst_b_result = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_mst_b_result);
    HwcDisplay& mst_b = get_mst_b_result->Get();
    ASSERT_EQ(mst_b.SetPowerMode(HwcDisplay::PowerMode::kOn),
              HwcDisplay::Error::kNone);
    ASSERT_TRUE(mst_b.CreateLayer(1));
  }
  {
    auto get_mst_c_result = hwc.GetMutableDisplay(2);
    ASSERT_TRUE(get_mst_c_result);
    HwcDisplay& mst_c = get_mst_c_result->Get();
    ASSERT_EQ(mst_c.SetPowerMode(HwcDisplay::PowerMode::kOn),
              HwcDisplay::Error::kNone);
    ASSERT_TRUE(mst_c.CreateLayer(1));
  }
  sink->ClearHistory();

  // Start HDCP on all displays.
  {
    auto get_mst_b_result = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_mst_b_result);
    HwcDisplay& mst_b = get_mst_b_result->Get();
    ASSERT_TRUE(mst_b.StartHdcp());
    EXPECT_EQ(mst_b.GetHdcpController()->GetPendingContentType(),
              HdcpContentType::kType1);
  }
  {
    auto get_mst_c_result = hwc.GetMutableDisplay(2);
    ASSERT_TRUE(get_mst_c_result);
    HwcDisplay& mst_c = get_mst_c_result->Get();
    ASSERT_TRUE(mst_c.StartHdcp());
    EXPECT_EQ(mst_c.GetHdcpController()->GetPendingContentType(),
              HdcpContentType::kType1);
  }

  // Hotplugging a sibling MST display on the same physical port (mst:95) must
  // invalidate mst_b's cached Type 1 support while leaving unrelated port
  // mst:96 (mst_c) untouched.
  sink->SetTestCommitHook(
      [](const std::vector<std::pair<AtomicStateManager*, AtomicCommitArgs>>&
             args) {
        if (args.size() == 1U &&
            args[0].second.hdcp_content_type == HdcpContentType::kType1 &&
            !args[0].second.composition) {
          return CommitStatus::Failure(-EINVAL);
        }
        return CommitStatus::Success();
      });

  auto mst_a_pipe = CreatePipeline(/*is_external=*/true);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
  auto* mst_a_conn = static_cast<FakeDrmConnector*>(
      mst_a_pipe->connector->Get());
  mst_a_conn->SetMstPath("mst:95-2");
  mst_a_conn->SetContentProtectionPropertySupported(true);
  mst_a_conn->SetHdcpContentTypePropertySupported(true);
  ASSERT_TRUE(hwc.BindDisplay(mst_a_pipe));
  hwc.FinalizeDisplayBinding();

  {
    auto get_mst_b_result = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_mst_b_result);
    HwcDisplay& mst_b = get_mst_b_result->Get();
    (void)mst_b.ValidateStagedComposition();
    EXPECT_EQ(mst_b.GetHdcpController()->GetPendingContentType(),
              HdcpContentType::kType0);
  }
  {
    auto get_mst_c_result = hwc.GetMutableDisplay(2);
    ASSERT_TRUE(get_mst_c_result);
    HwcDisplay& mst_c = get_mst_c_result->Get();
    (void)mst_c.ValidateStagedComposition();
    EXPECT_EQ(mst_c.GetHdcpController()->GetPendingContentType(),
              HdcpContentType::kType1);
  }

  // Unplugging the sibling on mst:95 (after KMS deletes the dynamic connector
  // and frees its PATH blob) must still invalidate mst_b's cache using the
  // cached MST path so Type 1 is re-probed and restored once accepted.
  sink->SetTestCommitHook(nullptr);
  mst_a_conn->MarkDeleted();
  ASSERT_TRUE(hwc.UnbindDisplay(mst_a_pipe));
  hwc.FinalizeDisplayBinding();
  {
    auto get_mst_b_result = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_mst_b_result);
    HwcDisplay& mst_b = get_mst_b_result->Get();
    (void)mst_b.ValidateStagedComposition();
    EXPECT_EQ(mst_b.GetHdcpController()->GetPendingContentType(),
              HdcpContentType::kType1);
  }
}

TEST_F(DrmHwcTest, ReplaceDisplayInvalidatesHdcpType1CacheOnOldAndNewMstPorts) {
  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  auto mst_b_pipe = CreatePipeline(/*is_external=*/true);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
  auto* mst_b_conn = static_cast<FakeDrmConnector*>(
      mst_b_pipe->connector->Get());
  mst_b_conn->SetMstPath("mst:95-1");
  mst_b_conn->SetContentProtectionPropertySupported(true);
  mst_b_conn->SetHdcpContentTypePropertySupported(true);
  ASSERT_TRUE(hwc.BindDisplay(mst_b_pipe));
  hwc.FinalizeDisplayBinding();

  auto mst_c_pipe = CreatePipeline(/*is_external=*/true);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
  auto* mst_c_conn = static_cast<FakeDrmConnector*>(
      mst_c_pipe->connector->Get());
  mst_c_conn->SetMstPath("mst:96-1");
  mst_c_conn->SetContentProtectionPropertySupported(true);
  mst_c_conn->SetHdcpContentTypePropertySupported(true);
  ASSERT_TRUE(hwc.BindDisplay(mst_c_pipe));
  hwc.FinalizeDisplayBinding();

  auto mst_d_pipe = CreatePipeline(/*is_external=*/true);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
  auto* mst_d_conn = static_cast<FakeDrmConnector*>(
      mst_d_pipe->connector->Get());
  mst_d_conn->SetMstPath("mst:97-1");
  mst_d_conn->SetContentProtectionPropertySupported(true);
  mst_d_conn->SetHdcpContentTypePropertySupported(true);
  ASSERT_TRUE(hwc.BindDisplay(mst_d_pipe));
  hwc.FinalizeDisplayBinding();

  auto mst_old_pipe = CreatePipeline(/*is_external=*/true);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
  auto* mst_old_conn = static_cast<FakeDrmConnector*>(
      mst_old_pipe->connector->Get());
  mst_old_conn->SetMstPath("mst:95-2");
  mst_old_conn->SetContentProtectionPropertySupported(true);
  mst_old_conn->SetHdcpContentTypePropertySupported(true);
  ASSERT_TRUE(hwc.BindDisplay(mst_old_pipe));
  hwc.FinalizeDisplayBinding();

  auto* sink = fake_device->GetFakeAtomicCommitSink();
  // Set power mode and create a layer for each display.
  {
    auto get_mst_b_result = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_mst_b_result);
    HwcDisplay& mst_b = get_mst_b_result->Get();
    ASSERT_EQ(mst_b.SetPowerMode(HwcDisplay::PowerMode::kOn),
              HwcDisplay::Error::kNone);
    ASSERT_TRUE(mst_b.CreateLayer(1));
  }
  {
    auto get_mst_c_result = hwc.GetMutableDisplay(2);
    ASSERT_TRUE(get_mst_c_result);
    HwcDisplay& mst_c = get_mst_c_result->Get();
    ASSERT_EQ(mst_c.SetPowerMode(HwcDisplay::PowerMode::kOn),
              HwcDisplay::Error::kNone);
    ASSERT_TRUE(mst_c.CreateLayer(1));
  }
  {
    auto get_mst_d_result = hwc.GetMutableDisplay(3);
    ASSERT_TRUE(get_mst_d_result);
    HwcDisplay& mst_d = get_mst_d_result->Get();
    ASSERT_EQ(mst_d.SetPowerMode(HwcDisplay::PowerMode::kOn),
              HwcDisplay::Error::kNone);
    ASSERT_TRUE(mst_d.CreateLayer(1));
  }
  sink->ClearHistory();

  // Start HDCP on all displays.
  {
    auto get_mst_b_result = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_mst_b_result);
    HwcDisplay& mst_b = get_mst_b_result->Get();
    ASSERT_TRUE(mst_b.StartHdcp());
    EXPECT_EQ(mst_b.GetHdcpController()->GetPendingContentType(),
              HdcpContentType::kType1);
  }
  {
    auto get_mst_c_result = hwc.GetMutableDisplay(2);
    ASSERT_TRUE(get_mst_c_result);
    HwcDisplay& mst_c = get_mst_c_result->Get();
    ASSERT_TRUE(mst_c.StartHdcp());
    EXPECT_EQ(mst_c.GetHdcpController()->GetPendingContentType(),
              HdcpContentType::kType1);
  }
  {
    auto get_mst_d_result = hwc.GetMutableDisplay(3);
    ASSERT_TRUE(get_mst_d_result);
    HwcDisplay& mst_d = get_mst_d_result->Get();
    ASSERT_TRUE(mst_d.StartHdcp());
    EXPECT_EQ(mst_d.GetHdcpController()->GetPendingContentType(),
              HdcpContentType::kType1);
  }

  sink->SetTestCommitHook(
      [](const std::vector<std::pair<AtomicStateManager*, AtomicCommitArgs>>&
             args) {
        if (args.size() == 1U &&
            args[0].second.hdcp_content_type == HdcpContentType::kType1 &&
            !args[0].second.composition) {
          return CommitStatus::Failure(-EINVAL);
        }
        return CommitStatus::Success();
      });

  // Replacing a deleted MST pipeline on mst:95 with a pipeline on mst:96 must
  // invalidate both old-port (mst_b) and new-port (mst_c) siblings while
  // leaving unrelated port mst:97 (mst_d) cached.
  auto mst_new_pipe = CreatePipeline(/*is_external=*/true);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
  auto* mst_new_conn = static_cast<FakeDrmConnector*>(
      mst_new_pipe->connector->Get());
  mst_new_conn->SetMstPath("mst:96-2");
  mst_new_conn->SetContentProtectionPropertySupported(true);
  mst_new_conn->SetHdcpContentTypePropertySupported(true);

  mst_old_conn->MarkDeleted();
  ASSERT_TRUE(hwc.ReplaceDisplay(mst_old_pipe, mst_new_pipe));
  hwc.FinalizeDisplayBinding();

  {
    auto get_mst_b_result = hwc.GetMutableDisplay(1);
    ASSERT_TRUE(get_mst_b_result);
    HwcDisplay& mst_b = get_mst_b_result->Get();
    (void)mst_b.ValidateStagedComposition();
    EXPECT_EQ(mst_b.GetHdcpController()->GetPendingContentType(),
              HdcpContentType::kType0);
  }
  {
    auto get_mst_c_result = hwc.GetMutableDisplay(2);
    ASSERT_TRUE(get_mst_c_result);
    HwcDisplay& mst_c = get_mst_c_result->Get();
    (void)mst_c.ValidateStagedComposition();
    EXPECT_EQ(mst_c.GetHdcpController()->GetPendingContentType(),
              HdcpContentType::kType0);
  }
  {
    auto get_mst_d_result = hwc.GetMutableDisplay(3);
    ASSERT_TRUE(get_mst_d_result);
    HwcDisplay& mst_d = get_mst_d_result->Get();
    (void)mst_d.ValidateStagedComposition();
    EXPECT_EQ(mst_d.GetHdcpController()->GetPendingContentType(),
              HdcpContentType::kType1);
  }
  sink->SetTestCommitHook(nullptr);
}

TEST_F(DrmHwcTest, MstHotplugPropagatesActiveSiblingHdcpOnSamePhysicalPort) {
  const ScopedTestProperty
      disable_hdcp_prop("vendor.hwc.drm.enable_hdcp_on_hotplug", "0");
  ReloadPropertiesForTest();

  constexpr DisplayHandle kFirstMstHandle = 1;
  constexpr DisplayHandle kIdleSiblingHandle = 2;
  constexpr DisplayHandle kHotplugSiblingHandle = 3;
  constexpr DisplayHandle kOtherPortMstHandle = 4;
  constexpr DisplayHandle kOtherDevMstHandle = 5;

  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  auto* mst_1_conn = fake_device->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(mst_1_conn, nullptr);
  mst_1_conn->SetMstPath("mst:95-1");
  mst_1_conn->SetContentProtectionPropertySupported(true);
  mst_1_conn->SetHdcpContentTypePropertySupported(true);
  auto mst_1_pipe = CreatePipeline(*mst_1_conn);
  ASSERT_TRUE(hwc.BindDisplay(mst_1_pipe));
  hwc.FinalizeDisplayBinding();

  {
    auto mst_1 = hwc.GetConstDisplay(kFirstMstHandle);
    ASSERT_TRUE(mst_1);
    ASSERT_NE(mst_1->Get().GetHdcpController(), nullptr);
    EXPECT_EQ(mst_1->Get().GetHdcpController()->GetHdcpState(),
              HdcpController::HdcpState::kUndesired);
  }

  // Binding a sibling when no MST display on mst:95 has HDCP active must leave
  // HDCP undesired.
  auto* idle_conn = fake_device->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(idle_conn, nullptr);
  idle_conn->SetMstPath("mst:95-2");
  idle_conn->SetContentProtectionPropertySupported(true);
  idle_conn->SetHdcpContentTypePropertySupported(true);
  auto idle_pipe = CreatePipeline(*idle_conn);
  ASSERT_TRUE(hwc.BindDisplay(idle_pipe));
  hwc.FinalizeDisplayBinding();

  {
    auto idle_mst = hwc.GetConstDisplay(kIdleSiblingHandle);
    ASSERT_TRUE(idle_mst);
    ASSERT_NE(idle_mst->Get().GetHdcpController(), nullptr);
    EXPECT_EQ(idle_mst->Get().GetHdcpController()->GetHdcpState(),
              HdcpController::HdcpState::kUndesired);
  }
  EXPECT_TRUE(hwc.prepared_hdcp_starts.empty());
  ASSERT_TRUE(hwc.UnbindDisplay(idle_pipe));
  hwc.FinalizeDisplayBinding();

  // Simulate Sink 1 authenticated with Type 0 content on mst:95 while a Type 1
  // capable Sink 2 is hotplugged onto the same MST hub without kernel HDCP
  // termination on Sink 1.
  auto* sink = fake_device->GetFakeAtomicCommitSink();
  sink->SetTestCommitHook(
      [](const std::vector<std::pair<AtomicStateManager*, AtomicCommitArgs>>&
             args) {
        if (args.size() == 1U &&
            args[0].second.hdcp_content_type == HdcpContentType::kType1 &&
            !args[0].second.composition) {
          return CommitStatus::Failure(-EINVAL);
        }
        return CommitStatus::Success();
      });

  mst_1_conn->SetContentProtectionEnabled(true);
  {
    auto mst_1 = hwc.GetMutableDisplay(kFirstMstHandle);
    ASSERT_TRUE(mst_1);
    ASSERT_EQ(mst_1->Get().SetPowerMode(HwcDisplay::PowerMode::kOn),
              HwcDisplay::Error::kNone);
    ASSERT_TRUE(mst_1->Get().StartHdcp());
    EXPECT_EQ(mst_1->Get().GetHdcpController()->GetPendingContentType(),
              HdcpContentType::kType0);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
    auto* hdcp_1 = const_cast<HdcpController*>(
        mst_1->Get().GetHdcpController());
    hdcp_1->Requested();
    ASSERT_TRUE(hwc.WaitForHdcpEventCount(1U));
    ASSERT_EQ(hdcp_1->GetHdcpState(), HdcpController::HdcpState::kEnabled);
  }

  auto* mst_2_conn = fake_device->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(mst_2_conn, nullptr);
  mst_2_conn->SetMstPath("mst:95-2");
  mst_2_conn->SetContentProtectionPropertySupported(true);
  mst_2_conn->SetHdcpContentTypePropertySupported(true);
  auto mst_2_pipe = CreatePipeline(*mst_2_conn);
  ASSERT_TRUE(hwc.BindDisplay(mst_2_pipe));
  hwc.FinalizeDisplayBinding();

  ASSERT_EQ(hwc.prepared_hdcp_starts.size(), 1U);
  EXPECT_EQ(hwc.prepared_hdcp_starts[0], kHotplugSiblingHandle);

  {
    auto mst_2 = hwc.GetMutableDisplay(kHotplugSiblingHandle);
    ASSERT_TRUE(mst_2);
    ASSERT_NE(mst_2->Get().GetHdcpController(), nullptr);
    EXPECT_EQ(mst_2->Get().GetHdcpController()->GetHdcpState(),
              HdcpController::HdcpState::kDesired);
    ASSERT_EQ(mst_2->Get().SetPowerMode(HwcDisplay::PowerMode::kOn),
              HwcDisplay::Error::kNone);
    ASSERT_TRUE(mst_2->Get().CreateLayer(1));
    (void)mst_2->Get().ValidateStagedComposition();
    EXPECT_EQ(mst_2->Get().GetHdcpController()->GetPendingContentType(),
              HdcpContentType::kType0);
  }

  // Hotplugging on a different physical port (mst:96) or a separate DrmDevice
  // must not inherit mst:95's HDCP session.
  auto* other_port_conn = fake_device->AddPipelineResources(
      /*is_external=*/true);
  ASSERT_NE(other_port_conn, nullptr);
  other_port_conn->SetMstPath("mst:96-1");
  other_port_conn->SetContentProtectionPropertySupported(true);
  other_port_conn->SetHdcpContentTypePropertySupported(true);
  auto other_port_pipe = CreatePipeline(*other_port_conn);
  ASSERT_TRUE(hwc.BindDisplay(other_port_pipe));
  hwc.FinalizeDisplayBinding();

  {
    auto other_port = hwc.GetConstDisplay(kOtherPortMstHandle);
    ASSERT_TRUE(other_port);
    ASSERT_NE(other_port->Get().GetHdcpController(), nullptr);
    EXPECT_EQ(other_port->Get().GetHdcpController()->GetHdcpState(),
              HdcpController::HdcpState::kUndesired);
  }

  FakeDrmDevice other_dev(&hwc.GetResMan(), /*index=*/1);
  other_dev.GetFakeAtomicCommitSink()->SetDriveStateManager(true);
  auto* other_dev_conn = other_dev.AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(other_dev_conn, nullptr);
  other_dev_conn->SetMstPath("mst:95-3");
  other_dev_conn->SetContentProtectionPropertySupported(true);
  other_dev_conn->SetHdcpContentTypePropertySupported(true);
  std::shared_ptr<DrmDisplayPipeline>
      other_dev_pipe = other_dev.GetBackend().CreatePipeline(*other_dev_conn);
  ASSERT_TRUE(hwc.BindDisplay(other_dev_pipe));
  hwc.FinalizeDisplayBinding();

  {
    auto other_dev_disp = hwc.GetConstDisplay(kOtherDevMstHandle);
    ASSERT_TRUE(other_dev_disp);
    ASSERT_NE(other_dev_disp->Get().GetHdcpController(), nullptr);
    EXPECT_EQ(other_dev_disp->Get().GetHdcpController()->GetHdcpState(),
              HdcpController::HdcpState::kUndesired);
  }
  EXPECT_EQ(hwc.prepared_hdcp_starts.size(), 1U);

  // Client detach must still reset client-initiated MST HDCP state on all MST
  // displays even when hotplug HDCP is enabled for SST displays.
  const ScopedTestProperty
      enable_hdcp_prop("vendor.hwc.drm.enable_hdcp_on_hotplug", "1");
  ReloadPropertiesForTest();
  hwc.DetachClient(/*had_callback=*/true);
  {
    auto mst_1 = hwc.GetConstDisplay(kFirstMstHandle);
    auto mst_2 = hwc.GetConstDisplay(kHotplugSiblingHandle);
    ASSERT_TRUE(mst_1);
    ASSERT_TRUE(mst_2);
    EXPECT_EQ(mst_1->Get().GetHdcpController()->GetHdcpState(),
              HdcpController::HdcpState::kUndesired);
    EXPECT_EQ(mst_2->Get().GetHdcpController()->GetHdcpState(),
              HdcpController::HdcpState::kUndesired);
  }

  ASSERT_TRUE(hwc.UnbindDisplay(other_dev_pipe));
  hwc.FinalizeDisplayBinding();
  sink->SetTestCommitHook(nullptr);
}

TEST_F(DrmHwcTest, ReplaceDisplayPropagatesActiveMstSiblingHdcp) {
  constexpr DisplayHandle kActiveSiblingHandle = 1;
  constexpr DisplayHandle kReplacedHandle = 2;

  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  auto* active_conn = fake_device->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(active_conn, nullptr);
  active_conn->SetMstPath("mst:96-1");
  active_conn->SetContentProtectionPropertySupported(true);
  active_conn->SetHdcpContentTypePropertySupported(true);
  auto active_pipe = CreatePipeline(*active_conn);
  ASSERT_TRUE(hwc.BindDisplay(active_pipe));
  hwc.FinalizeDisplayBinding();

  auto* old_conn = fake_device->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(old_conn, nullptr);
  old_conn->SetMstPath("mst:95-1");
  old_conn->SetContentProtectionPropertySupported(true);
  old_conn->SetHdcpContentTypePropertySupported(true);
  auto old_pipe = CreatePipeline(*old_conn);
  ASSERT_TRUE(hwc.BindDisplay(old_pipe));
  hwc.FinalizeDisplayBinding();

  {
    auto active_mst = hwc.GetMutableDisplay(kActiveSiblingHandle);
    ASSERT_TRUE(active_mst);
    ASSERT_TRUE(active_mst->Get().StartHdcp());
    ASSERT_EQ(active_mst->Get().GetHdcpController()->GetHdcpState(),
              HdcpController::HdcpState::kDesired);
  }
  {
    auto replaced_mst = hwc.GetConstDisplay(kReplacedHandle);
    ASSERT_TRUE(replaced_mst);
    ASSERT_EQ(replaced_mst->Get().GetHdcpController()->GetHdcpState(),
              HdcpController::HdcpState::kUndesired);
  }

  auto* new_conn = fake_device->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(new_conn, nullptr);
  new_conn->SetMstPath("mst:96-2");
  new_conn->SetContentProtectionPropertySupported(true);
  new_conn->SetHdcpContentTypePropertySupported(true);
  auto new_pipe = CreatePipeline(*new_conn);

  old_conn->MarkDeleted();
  hwc.prepared_hdcp_starts.clear();
  ASSERT_TRUE(hwc.ReplaceDisplay(old_pipe, new_pipe));
  hwc.FinalizeDisplayBinding();

  ASSERT_EQ(hwc.prepared_hdcp_starts.size(), 1U);
  EXPECT_EQ(hwc.prepared_hdcp_starts[0], kReplacedHandle);
  {
    auto replaced_mst = hwc.GetConstDisplay(kReplacedHandle);
    ASSERT_TRUE(replaced_mst);
    ASSERT_NE(replaced_mst->Get().GetHdcpController(), nullptr);
    EXPECT_EQ(replaced_mst->Get().GetHdcpController()->GetHdcpState(),
              HdcpController::HdcpState::kDesired);
  }
}

TEST_F(DrmHwcTest,
       StartHdcpPropagatesOnlyToSameDeviceMstSiblingsAndSkipsHeadless) {
  constexpr DisplayHandle kFirstMstHandle = 1;
  constexpr DisplayHandle kSiblingMstHandle = 2;
  constexpr DisplayHandle kOtherPortMstHandle = 3;
  constexpr DisplayHandle kOtherDevMstHandle = 4;

  auto primary_pipe = CreatePipeline(/*is_external=*/false);
  ASSERT_TRUE(hwc.BindDisplay(primary_pipe));
  hwc.FinalizeDisplayBinding();

  auto* mst_1_conn = fake_device->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(mst_1_conn, nullptr);
  mst_1_conn->SetMstPath("mst:95-1");
  mst_1_conn->SetContentProtectionPropertySupported(true);
  mst_1_conn->SetHdcpContentTypePropertySupported(true);
  auto mst_1_pipe = CreatePipeline(*mst_1_conn);
  ASSERT_TRUE(hwc.BindDisplay(mst_1_pipe));
  hwc.FinalizeDisplayBinding();

  auto* mst_2_conn = fake_device->AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(mst_2_conn, nullptr);
  mst_2_conn->SetMstPath("mst:95-2");
  mst_2_conn->SetContentProtectionPropertySupported(true);
  mst_2_conn->SetHdcpContentTypePropertySupported(true);
  auto mst_2_pipe = CreatePipeline(*mst_2_conn);
  ASSERT_TRUE(hwc.BindDisplay(mst_2_pipe));
  hwc.FinalizeDisplayBinding();

  auto* other_port_conn = fake_device->AddPipelineResources(
      /*is_external=*/true);
  ASSERT_NE(other_port_conn, nullptr);
  other_port_conn->SetMstPath("mst:96-1");
  other_port_conn->SetContentProtectionPropertySupported(true);
  other_port_conn->SetHdcpContentTypePropertySupported(true);
  auto other_port_pipe = CreatePipeline(*other_port_conn);
  ASSERT_TRUE(hwc.BindDisplay(other_port_pipe));
  hwc.FinalizeDisplayBinding();

  FakeDrmDevice other_dev(&hwc.GetResMan(), /*index=*/1);
  other_dev.GetFakeAtomicCommitSink()->SetDriveStateManager(true);
  auto* other_dev_conn = other_dev.AddPipelineResources(/*is_external=*/true);
  ASSERT_NE(other_dev_conn, nullptr);
  other_dev_conn->SetMstPath("mst:95-3");
  other_dev_conn->SetContentProtectionPropertySupported(true);
  other_dev_conn->SetHdcpContentTypePropertySupported(true);
  std::shared_ptr<DrmDisplayPipeline>
      other_dev_pipe = other_dev.GetBackend().CreatePipeline(*other_dev_conn);
  ASSERT_TRUE(hwc.BindDisplay(other_dev_pipe));
  hwc.FinalizeDisplayBinding();

  // Put kPrimaryDisplay into headless mode (null pipeline) while MST displays
  // remain bound so StartHdcp() exercises GetMstSiblings() alongside both a
  // headless display and a cross-device MST display.
  {
    auto primary = hwc.GetMutableDisplay(kPrimaryDisplay);
    ASSERT_TRUE(primary);
    ASSERT_TRUE(primary->Get().SetPipeline({}));
    ASSERT_TRUE(primary->Get().IsInHeadlessMode());
  }

  hwc.prepared_hdcp_starts.clear();
  EXPECT_EQ(hwc.StartHdcp(kFirstMstHandle), DrmHwc::StartHdcpResult::kSuccess);

  constexpr size_t kExpectedPreparedStarts = 2;
  ASSERT_EQ(hwc.prepared_hdcp_starts.size(), kExpectedPreparedStarts);
  EXPECT_EQ(hwc.prepared_hdcp_starts[0], kFirstMstHandle);
  EXPECT_EQ(hwc.prepared_hdcp_starts[1], kSiblingMstHandle);

  {
    auto mst_1 = hwc.GetConstDisplay(kFirstMstHandle);
    auto mst_2 = hwc.GetConstDisplay(kSiblingMstHandle);
    auto other_port = hwc.GetConstDisplay(kOtherPortMstHandle);
    auto other_dev_disp = hwc.GetConstDisplay(kOtherDevMstHandle);
    ASSERT_TRUE(mst_1);
    ASSERT_TRUE(mst_2);
    ASSERT_TRUE(other_port);
    ASSERT_TRUE(other_dev_disp);
    EXPECT_EQ(mst_1->Get().GetHdcpController()->GetHdcpState(),
              HdcpController::HdcpState::kDesired);
    EXPECT_EQ(mst_2->Get().GetHdcpController()->GetHdcpState(),
              HdcpController::HdcpState::kDesired);
    EXPECT_EQ(other_port->Get().GetHdcpController()->GetHdcpState(),
              HdcpController::HdcpState::kUndesired);
    EXPECT_EQ(other_dev_disp->Get().GetHdcpController()->GetHdcpState(),
              HdcpController::HdcpState::kUndesired);
  }

  // Starting HDCP on a headless display when forced HDCP is active must also
  // succeed without dereferencing a null pipeline.
  {
    const ScopedTestProperty force_hdcp_prop("vendor.hwc.drm.force_hdcp_level",
                                             "0");
    EXPECT_EQ(hwc.StartHdcp(kPrimaryDisplay),
              DrmHwc::StartHdcpResult::kSuccess);
  }

  ASSERT_TRUE(hwc.UnbindDisplay(other_dev_pipe));
  hwc.FinalizeDisplayBinding();
}

// NOLINTEND(bugprone-unchecked-optional-access)

}  // namespace android::drm_hwcomposer
