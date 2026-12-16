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

#include "early_animation/EarlyBootAnimation.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <android-base/file.h>
#include <android-base/unique_fd.h>
#include <drm_fourcc.h>
#include <drm_mode.h>
#include <fcntl.h>  // IWYU pragma: keep
#if HAS_LZ4
#include <lz4.h>
#endif
#include <sys/eventfd.h>
#include <sys/types.h>
#include <unistd.h>
#include <xf86drmMode.h>

#include "bufferinfo/BufferInfo.h"
#include "compositor/DisplayInfo.h"
#include "compositor/LayerData.h"
#include "drm/AtomicStateManager.h"
#include "drm/CommitStatus.h"
#include "drm/DrmHwc.h"
#include "drm/DrmMode.h"
#include "drm/DrmTestUtils.h"
#include "hwc/HwcDisplay.h"
#include "hwc/HwcDisplayConfigs.h"
#include "hwc/HwcLayer.h"
#include "utils/TestUtils.h"
#include "utils/fd.h"
#include "utils/properties.h"

namespace android::drm_hwcomposer {

namespace {

class StubDrmHwc : public DrmHwc {
 public:
  bool HasCallback() const override {
    return false;
  }
  void SendVsyncEventToClient(DisplayHandle /*display_handle*/,
                              int64_t /*timestamp*/,
                              uint32_t /*vsync_period*/) const override {
  }
  void SendVsyncPeriodTimingChangedEventToClient(
      DisplayHandle /*display_handle*/, int64_t /*timestamp*/) const override {
  }
  void SendRefreshEventToClient(DisplayHandle /*display_handle*/) override {
  }
  void SendHotplugEventToClient(DisplayHandle /*display_handle*/,
                                DisplayStatus /*display_status*/) override {
  }
  void SendHdcpLevelsChangedEventToClient(
      DisplayHandle /*display_handle*/,
      std::optional<HdcpContentType> /*current_hdcp_level*/) override {
  }
};

#if HAS_LIBDISPLAY_INFO
std::vector<uint8_t> MakeTestEdid(const std::string& pnp_id,
                                  uint16_t product_code) {
  constexpr size_t kEdidBlockSize = 128;
  constexpr size_t kMfgOffset = 8;
  constexpr size_t kProductOffset = 10;
  constexpr size_t kVersionOffset = 18;
  constexpr size_t kVideoInputOffset = 20;
  constexpr size_t kChecksumOffset = 127;
  constexpr uint8_t kDigitalVideoInput = 0x80;
  std::vector<uint8_t> edid(kEdidBlockSize, 0);
  for (size_t i = 1; i < 7; ++i) {
    edid[i] = 0xFF;
  }
  const auto c0 = static_cast<uint16_t>((pnp_id[0] - 'A' + 1) & 0x1F);
  const auto c1 = static_cast<uint16_t>((pnp_id[1] - 'A' + 1) & 0x1F);
  const auto c2 = static_cast<uint16_t>((pnp_id[2] - 'A' + 1) & 0x1F);
  const auto mfg = static_cast<uint16_t>((c0 << 10U) | (c1 << 5U) | c2);
  edid[kMfgOffset] = static_cast<uint8_t>((mfg >> 8U) & 0xFFU);
  edid[kMfgOffset + 1] = static_cast<uint8_t>(mfg & 0xFFU);
  edid[kProductOffset] = static_cast<uint8_t>(product_code & 0xFFU);
  edid[kProductOffset + 1] = static_cast<uint8_t>((product_code >> 8U) & 0xFFU);
  edid[kVersionOffset] = 1;
  edid[kVersionOffset + 1] = 4;
  edid[kVideoInputOffset] = kDigitalVideoInput;
  uint8_t sum = 0;
  for (size_t i = 0; i < kChecksumOffset; ++i) {
    sum = static_cast<uint8_t>(sum + edid[i]);
  }
  edid[kChecksumOffset] = static_cast<uint8_t>(0U - sum);
  return edid;
}
#endif  // HAS_LIBDISPLAY_INFO

}  // namespace

class EarlyBootAnimationTest : public ::testing::Test {
 protected:
  using AnimationHeader = EarlyBootAnimation::AnimationHeader;
  using AnimationState = EarlyBootAnimation::AnimationState;

  void SetUp() override {
    anim_ = std::unique_ptr<EarlyBootAnimation>(
        new EarlyBootAnimation(nullptr));
  }

  void TearDown() override {
    anim_.reset();
    stub_hwc_.DeinitDisplays();
    test_display_.reset();
    fake_device_.reset();
  }

  HwcDisplay* CreatePrimaryDisplay() {
    anim_.reset();
    test_display_ = std::make_unique<HwcDisplay>(kPrimaryDisplay,
                                                 /*is_virtual=*/false,
                                                 &stub_hwc_);
    return test_display_.get();
  }

  HwcDisplay* CreatePrimaryDisplayWithPipeline(std::vector<DrmMode> modes) {
    anim_.reset();
    test_display_.reset();
    fake_device_ = std::make_unique<FakeDrmDevice>(&stub_hwc_.GetResMan());
    fake_device_->AddPipelineResourcesWithModes(std::move(modes),
                                                /*is_external=*/false);
    auto pipeline = fake_device_->GetBackend().CreatePipeline(
        *fake_device_->GetConnectors().back());
    if (pipeline == nullptr) {
      return nullptr;
    }
    test_display_ = std::make_unique<HwcDisplay>(kPrimaryDisplay,
                                                 /*is_virtual=*/false,
                                                 &stub_hwc_);
    test_display_->SetPipeline(std::move(pipeline));
    return test_display_.get();
  }

  HwcDisplay* CreatePrimaryDisplayWithPipeline(uint16_t width, uint16_t height,
                                               uint32_t vrefresh) {
    return CreatePrimaryDisplayWithPipeline(
        {CreateFakeDrmMode(width, height, vrefresh)});
  }

#if HAS_LIBDISPLAY_INFO
  HwcDisplay* CreatePrimaryDisplayWithEdid(uint16_t width, uint16_t height,
                                           uint32_t vrefresh,
                                           std::vector<uint8_t> edid_bytes) {
    anim_.reset();
    test_display_.reset();
    fake_device_ = std::make_unique<FakeDrmDevice>(&stub_hwc_.GetResMan());
    FakeDrmConnector* connector = fake_device_->AddPipelineResourcesWithModes(
        {CreateFakeDrmMode(width, height, vrefresh)}, /*is_external=*/false);
    connector->SetEdidBlobData(std::move(edid_bytes));
    auto pipeline = fake_device_->GetBackend().CreatePipeline(*connector);
    if (pipeline == nullptr) {
      return nullptr;
    }
    test_display_ = std::make_unique<HwcDisplay>(kPrimaryDisplay,
                                                 /*is_virtual=*/false,
                                                 &stub_hwc_);
    test_display_->SetPipeline(std::move(pipeline));
    return test_display_.get();
  }
#endif  // HAS_LIBDISPLAY_INFO

  HwcDisplay* CreateBoundPrimaryDisplayWithModes(std::vector<DrmMode> modes) {
    anim_.reset();
    stub_hwc_.DeinitDisplays();
    test_display_.reset();
    fake_device_ = std::make_unique<FakeDrmDevice>(&stub_hwc_.GetResMan());
    fake_device_->GetFakeAtomicCommitSink()->SetDriveStateManager(true);
    fake_device_->AddPipelineResourcesWithModes(std::move(modes),
                                                /*is_external=*/false);
    auto pipeline = fake_device_->GetBackend().CreatePipeline(
        *fake_device_->GetConnectors().back());
    if (pipeline == nullptr || !stub_hwc_.BindDisplay(std::move(pipeline))) {
      return nullptr;
    }
    stub_hwc_.FinalizeDisplayBinding();
    auto display_res = stub_hwc_.GetMutableDisplay(kPrimaryDisplay);
    return display_res ? &display_res->Get() : nullptr;
  }

  void RecreateAnim(HwcDisplay* display, DrmHwc* hwc = nullptr) {
    anim_ = std::unique_ptr<EarlyBootAnimation>(
        new EarlyBootAnimation(display, hwc));
  }

  bool CreateAnimInstance(HwcDisplay* display, DrmHwc* hwc = nullptr) {
    anim_ = EarlyBootAnimation::CreateInstance(display, hwc);
    return anim_ != nullptr;
  }

  DrmHwc& GetStubHwc() {
    return stub_hwc_;
  }

  static android::base::unique_fd CreateSeekableFdWithData(const void* data,
                                                           size_t size) {
    TemporaryFile tf;
    // NOLINTNEXTLINE(misc-include-cleaner)
    int raw_fd = open(tf.path, O_RDWR | O_CLOEXEC);
    if (raw_fd < 0) {
      return {};
    }
    android::base::unique_fd fd(raw_fd);
    if (size > 0 && data != nullptr) {
      if (write(fd.get(), data, size) != static_cast<ssize_t>(size)) {
        return {};
      }
      lseek(fd.get(), 0, SEEK_SET);
    }
    return fd;
  }

  static HwcDisplayConfig MakeConfig(ConfigId id, uint16_t w, uint16_t h,
                                     uint32_t vrefresh, OutputType output_type,
                                     uint32_t group_id = 0) {
    drmModeModeInfo mode_info{};
    mode_info.hdisplay = w;
    mode_info.vdisplay = h;
    mode_info.vrefresh = vrefresh;
    mode_info.clock = 0;
    return HwcDisplayConfig{
        .id = id,
        .group_id = group_id,
        .mode = DrmMode(&mode_info),
        .output_type = output_type,
    };
  }

  bool ReadHeader(int fd) {
    return anim_->ReadHeader(fd);
  }

  bool ReadIndexTable(int fd) {
    return anim_->ReadIndexTable(fd);
  }

  static bool ReadFrame(int fd, size_t frame_size,
                        std::vector<uint8_t>& out_frame_buf) {
    return EarlyBootAnimation::ReadFrame(fd, frame_size, out_frame_buf);
  }

  bool ReadCompressedFrame(int fd, uint32_t frame_idx,
                           std::vector<uint8_t>& out_compressed_buf) {
    return anim_->ReadCompressedFrame(fd, frame_idx, out_compressed_buf);
  }

  bool DecompressAndWriteFrame(const std::vector<uint8_t>& compressed_buf,
                               uint32_t compressed_size, int back_idx,
                               uint32_t bytes_per_pixel,
                               std::vector<uint8_t>& decompressed_buf) {
    return anim_->DecompressAndWriteFrame(compressed_buf, compressed_size,
                                          back_idx, bytes_per_pixel,
                                          decompressed_buf);
  }

  void SetMockBuffer(int idx, void* addr, size_t size, uint32_t pitch,
                     int prime_fd) {
    anim_->buffers_[idx].mmap_addr = addr;
    anim_->buffers_[idx].mmap_size = size;
    anim_->buffers_[idx].pitch = pitch;
    anim_->buffers_[idx].prime_fd = prime_fd;
  }

  bool WriteFrameToDmaBuf(const std::vector<uint8_t>& frame_buf, int back_idx,
                          uint32_t bytes_per_pixel,
                          bool wait_for_recycle = false) {
    return anim_->WriteFrameToDmaBuf(frame_buf, back_idx, bytes_per_pixel,
                                     wait_for_recycle);
  }

  const SharedFd& GetBufferReleaseFence(size_t idx) const {
    return anim_->buffers_.at(idx).release_fence;
  }

  std::optional<size_t> GetFrontBufferIdx() const {
    return anim_->front_buffer_idx_;
  }

  void SetOffsets(uint32_t offset_x, uint32_t offset_y) {
    anim_->offset_x_ = offset_x;
    anim_->offset_y_ = offset_y;
  }

  void SetAnimLayerCreated(bool created) {
    anim_->anim_layer_created_ = created;
  }

  template <typename T>
  static std::vector<uint8_t> PixelBytes(T value) {
    std::vector<uint8_t> bytes(sizeof(T));
    std::memcpy(bytes.data(), &value, sizeof(T));
    return bytes;
  }

  void SetDumbBufferFillByte(uint8_t fill_byte) {
    if (fake_device_ != nullptr) {
      fake_device_->SetDumbBufferFillByte(fill_byte);
    }
  }

  uint32_t GetBufferPitch(size_t idx) const {
    return anim_->buffers_.at(idx).pitch;
  }

  void SetBufferPitch(size_t idx, uint32_t pitch) {
    anim_->buffers_.at(idx).pitch = pitch;
  }

  void TriggerFillOpaqueBlackMargins(void* dst, size_t buffer_size, size_t idx,
                                     uint32_t display_width,
                                     uint32_t display_height,
                                     uint32_t drm_format) const {
    anim_->FillOpaqueBlackMargins(dst, buffer_size, idx, display_width,
                                  display_height, drm_format);
  }

  std::vector<uint8_t> ReadBufferBytes(size_t idx) const {
    const void* addr = anim_->buffers_.at(idx).mmap_addr;
    const size_t size = anim_->buffers_.at(idx).mmap_size;
    if (addr == nullptr || size == 0) {
      return {};
    }
    std::vector<uint8_t> out(size);
    std::memcpy(out.data(), addr, size);
    return out;
  }

  bool TriggerValidateAndPresentFrame(int back_idx,
                                      uint32_t frame_count) const {
    return anim_->ValidateAndPresentFrame(back_idx, frame_count);
  }

  static constexpr ILayerId GetEarlyAnimLayerId() {
    return EarlyBootAnimation::kEarlyAnimLayerId;
  }

  void SetStateRunning() {
    anim_->state_ = EarlyBootAnimation::AnimationState::kRunning;
  }

  void HandleFrameHold() {
    anim_->HandleFrameHold();
  }

  bool TriggerStart() {
    return anim_->Start();
  }

  void TriggerStop() {
    anim_->Stop();
  }

  void WaitForCompletion() {
    anim_->WaitForCompletion();
  }

  const AnimationHeader& GetHeader() const {
    return anim_->header_;
  }

  void SetHeader(const AnimationHeader& h) {
    anim_->header_ = h;
  }

  bool IsCompressed() const {
    return anim_->compressed_;
  }

  const std::vector<uint32_t>& GetFrameSizes() const {
    return anim_->frame_sizes_;
  }

  const std::vector<uint64_t>& GetFrameOffsets() const {
    return anim_->frame_offsets_;
  }

  const std::string& GetAnimationPath() const {
    return anim_->animation_path_;
  }

  int GetFirstFrameHoldMs() const {
    return anim_->first_frame_hold_ms_;
  }

  static bool WriteRawAnimationFile(const TemporaryFile& tf, uint32_t width,
                                    uint32_t height, uint32_t num_frames,
                                    uint8_t fill_byte) {
    if (tf.fd < 0) {
      return false;
    }
    constexpr uint32_t kDefaultFps = 60;
    constexpr size_t kRgbaBytesPerPixel = 4;
    AnimationHeader h{};
    std::memcpy(h.magic.data(), "RAWF", h.magic.size());
    h.width = width;
    h.height = height;
    h.fps = kDefaultFps;
    h.num_frames = num_frames;
    h.format = DRM_FORMAT_ARGB8888;
    const size_t payload_size = static_cast<size_t>(width) * height *
                                kRgbaBytesPerPixel * num_frames;
    std::vector<uint8_t> buf(sizeof(h) + payload_size, fill_byte);
    std::memcpy(buf.data(), &h, sizeof(h));
    return write(tf.fd, buf.data(), buf.size()) ==
           static_cast<ssize_t>(buf.size());
  }

  static uint32_t CalculateMultiplier(float vrefresh, uint32_t anim_fps) {
    return EarlyBootAnimation::CalculateMultiplier(vrefresh, anim_fps);
  }

  static std::chrono::nanoseconds CalculateFrameDuration(float vrefresh,
                                                         uint32_t anim_fps) {
    return EarlyBootAnimation::CalculateFrameDuration(vrefresh, anim_fps);
  }

  static ConfigId SelectBestConfig(const HwcDisplayConfig* current,
                                   const std::vector<HwcDisplayConfig>& configs,
                                   float anim_fps) {
    return EarlyBootAnimation::SelectBestConfig(current, configs, anim_fps);
  }

  bool TriggerAllocateBuffers(uint32_t format,
                              const HwcDisplayConfig* current_config) {
    return anim_->AllocateBuffers(format, current_config);
  }

  void TriggerFreeBuffers() {
    anim_->FreeBuffers();
  }

  const HwcLayer* GetBufferLayer(size_t idx) const {
    return anim_->buffers_.at(idx).hwc_layer.get();
  }

  FakeAtomicCommitSink* GetFakeAtomicCommitSink() const {
    return fake_device_->GetFakeAtomicCommitSink();
  }

 private:
  ScopedTestProperty reset_bootanim_completed_{"vendor.hwc.bootanim.completed",
                                               ""};
  StubDrmHwc stub_hwc_;
  std::unique_ptr<FakeDrmDevice> fake_device_;
  std::unique_ptr<HwcDisplay> test_display_;
  std::unique_ptr<EarlyBootAnimation> anim_;
};

// NOLINTBEGIN(readability-magic-numbers)
TEST_F(EarlyBootAnimationTest, HeaderStructSizeAndMagic) {
  EXPECT_EQ(sizeof(AnimationHeader), 32U);

  AnimationHeader raw_header{};
  std::memcpy(raw_header.magic.data(), "RAWF", 4);
  EXPECT_EQ(std::memcmp(raw_header.magic.data(), "RAWF", 4), 0);

  AnimationHeader lz4_header{};
  std::memcpy(lz4_header.magic.data(), "LZ4F", 4);
  EXPECT_EQ(std::memcmp(lz4_header.magic.data(), "LZ4F", 4), 0);
}

TEST_F(EarlyBootAnimationTest, ReadHeaderValidRawf) {
  AnimationHeader h{};
  std::memcpy(h.magic.data(), "RAWF", 4);
  h.width = 1920;
  h.height = 1080;
  h.fps = 60;
  h.num_frames = 120;
  h.format = DRM_FORMAT_ARGB8888;
  h.hold_frame = 74;
  h.hold_duration_ms = 1000;

  android::base::unique_fd fd = CreateSeekableFdWithData(&h, sizeof(h));
  ASSERT_TRUE(fd.ok());

  EXPECT_TRUE(ReadHeader(fd.get()));
  EXPECT_FALSE(IsCompressed());
  EXPECT_EQ(GetHeader().width, 1920U);
  EXPECT_EQ(GetHeader().height, 1080U);
  EXPECT_EQ(GetHeader().fps, 60U);
  EXPECT_EQ(GetHeader().num_frames, 120U);
  EXPECT_EQ(GetHeader().hold_frame, 74U);
  EXPECT_EQ(GetHeader().hold_duration_ms, 1000U);
}

#if HAS_LZ4
TEST_F(EarlyBootAnimationTest, ReadHeaderValidLz4f) {
  AnimationHeader h{};
  std::memcpy(h.magic.data(), "LZ4F", 4);
  h.width = 2880;
  h.height = 1800;
  h.fps = 60;
  h.num_frames = 121;
  h.format = DRM_FORMAT_ARGB8888;

  android::base::unique_fd fd = CreateSeekableFdWithData(&h, sizeof(h));
  ASSERT_TRUE(fd.ok());

  EXPECT_TRUE(ReadHeader(fd.get()));
  EXPECT_TRUE(IsCompressed());
  EXPECT_EQ(GetHeader().width, 2880U);
}
#else
TEST_F(EarlyBootAnimationTest, ReadHeaderLz4fWithoutLz4SupportFails) {
  AnimationHeader h{};
  std::memcpy(h.magic.data(), "LZ4F", 4);
  h.width = 2880;
  h.height = 1800;
  h.fps = 60;
  h.num_frames = 121;
  h.format = DRM_FORMAT_ARGB8888;

  android::base::unique_fd fd = CreateSeekableFdWithData(&h, sizeof(h));
  ASSERT_TRUE(fd.ok());

  EXPECT_FALSE(ReadHeader(fd.get()));
}
#endif

TEST_F(EarlyBootAnimationTest,
       AllocateBuffersUsesSdrColorspaceAndTransferFor8And10Bpc) {
  HwcDisplay* display = CreatePrimaryDisplayWithPipeline(16, 16, 60);
  ASSERT_NE(display, nullptr);
  ASSERT_NE(display->GetCurrentConfig(), nullptr);

  const std::vector<uint32_t> formats = {
      DRM_FORMAT_ARGB8888,
      DRM_FORMAT_ARGB2101010,
  };
  const std::vector<const char*> magics = {
      "RAWF",
#if HAS_LZ4
      "LZ4F",
#endif
  };

  for (uint32_t format : formats) {
    for (const char* magic : magics) {
      RecreateAnim(display);
      AnimationHeader h{};
      std::memcpy(h.magic.data(), magic, 4);
      h.width = 8;
      h.height = 8;
      h.fps = 60;
      h.num_frames = 1;
      h.format = format;

      android::base::unique_fd fd = CreateSeekableFdWithData(&h, sizeof(h));
      ASSERT_TRUE(fd.ok());
      ASSERT_TRUE(ReadHeader(fd.get()));
      ASSERT_TRUE(TriggerAllocateBuffers(GetHeader().format,
                                         display->GetCurrentConfig()));

      for (size_t i = 0; i < 2; ++i) {
        const HwcLayer* layer = GetBufferLayer(i);
        ASSERT_NE(layer, nullptr);
        const LayerData& layer_data = layer->GetLayerData();
        ASSERT_TRUE(layer_data.bi.has_value());
        if (layer_data.bi.has_value()) {
          EXPECT_EQ(layer_data.bi->format, format);
        }
        EXPECT_EQ(layer_data.colorspace, HwcColorspace::kBt709);
        EXPECT_EQ(layer_data.transfer_func, TransferFunction::kSrgb);
      }
      TriggerFreeBuffers();
    }
  }
}

TEST_F(EarlyBootAnimationTest, ReadHeaderCorruptMagic) {
  AnimationHeader h{};
  std::memcpy(h.magic.data(), "BADM", 4);
  h.width = 1920;
  h.height = 1080;
  h.fps = 60;
  h.num_frames = 120;
  h.format = DRM_FORMAT_ARGB8888;

  android::base::unique_fd fd = CreateSeekableFdWithData(&h, sizeof(h));
  ASSERT_TRUE(fd.ok());

  EXPECT_FALSE(ReadHeader(fd.get()));
}

TEST_F(EarlyBootAnimationTest, ReadHeaderInvalidDimensions) {
  AnimationHeader h{};
  std::memcpy(h.magic.data(), "RAWF", 4);
  h.width = 0;
  h.height = 1080;
  h.fps = 60;
  h.num_frames = 120;
  h.format = DRM_FORMAT_ARGB8888;

  android::base::unique_fd fd = CreateSeekableFdWithData(&h, sizeof(h));
  ASSERT_TRUE(fd.ok());

  EXPECT_FALSE(ReadHeader(fd.get()));
}

TEST_F(EarlyBootAnimationTest, ReadHeaderInvalidFps) {
  AnimationHeader h{};
  std::memcpy(h.magic.data(), "RAWF", 4);
  h.width = 1920;
  h.height = 1080;
  h.fps = 0;
  h.num_frames = 120;
  h.format = DRM_FORMAT_ARGB8888;

  android::base::unique_fd fd = CreateSeekableFdWithData(&h, sizeof(h));
  ASSERT_TRUE(fd.ok());

  EXPECT_FALSE(ReadHeader(fd.get()));
}

TEST_F(EarlyBootAnimationTest, ReadIndexTableValid) {
  AnimationHeader h{};
  std::memcpy(h.magic.data(), "LZ4F", 4);
  h.width = 1920;
  h.height = 1080;
  h.fps = 60;
  h.num_frames = 3;
  h.format = DRM_FORMAT_ARGB8888;

  std::vector<uint32_t> frame_sizes = {1000, 2000, 1500};
  std::vector<uint8_t> payload(4500, 0xAB);

  std::vector<uint8_t> full_file;
  full_file.resize(sizeof(h) + (frame_sizes.size() * sizeof(uint32_t)) +
                   payload.size());
  std::memcpy(full_file.data(), &h, sizeof(h));
  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
  std::memcpy(full_file.data() + sizeof(h), frame_sizes.data(),
              frame_sizes.size() * sizeof(uint32_t));
  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
  std::memcpy(full_file.data() + sizeof(h) +
                  (frame_sizes.size() * sizeof(uint32_t)),
              payload.data(), payload.size());

  android::base::unique_fd fd = CreateSeekableFdWithData(full_file.data(),
                                                         full_file.size());
  ASSERT_TRUE(fd.ok());

  EXPECT_TRUE(ReadHeader(fd.get()));
  EXPECT_TRUE(ReadIndexTable(fd.get()));

  ASSERT_EQ(GetFrameSizes().size(), 3U);
  EXPECT_EQ(GetFrameSizes()[0], 1000U);
  EXPECT_EQ(GetFrameSizes()[1], 2000U);
  EXPECT_EQ(GetFrameSizes()[2], 1500U);

  ASSERT_EQ(GetFrameOffsets().size(), 3U);
  EXPECT_EQ(GetFrameOffsets()[0], 44U);
  EXPECT_EQ(GetFrameOffsets()[1], 1044U);
  EXPECT_EQ(GetFrameOffsets()[2], 3044U);
}

TEST_F(EarlyBootAnimationTest, ReadIndexTableCorruptFrameSize) {
  AnimationHeader h{};
  std::memcpy(h.magic.data(), "LZ4F", 4);
  h.width = 100;
  h.height = 100;
  h.fps = 60;
  h.num_frames = 1;
  h.format = DRM_FORMAT_ARGB8888;

  uint32_t huge_size = 10 * 1024 * 1024;
  std::vector<uint8_t> file_buf;
  file_buf.resize(sizeof(h) + sizeof(huge_size));
  std::memcpy(file_buf.data(), &h, sizeof(h));
  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
  std::memcpy(file_buf.data() + sizeof(h), &huge_size, sizeof(huge_size));

  android::base::unique_fd fd = CreateSeekableFdWithData(file_buf.data(),
                                                         file_buf.size());
  ASSERT_TRUE(fd.ok());

  EXPECT_TRUE(ReadHeader(fd.get()));
  EXPECT_FALSE(ReadIndexTable(fd.get()));
}

TEST_F(EarlyBootAnimationTest, FrameDurationAndMultiplierCalculation) {
  // 60 FPS animation on 60 Hz display -> multiplier 1, ~16.666 ms
  EXPECT_EQ(CalculateMultiplier(60.0F, 60), 1U);
  EXPECT_NEAR(CalculateFrameDuration(60.0F, 60).count(), 16666667, 100);

  // 60 FPS animation on 120 Hz display -> multiplier 2, ~16.666 ms
  EXPECT_EQ(CalculateMultiplier(120.0F, 60), 2U);
  EXPECT_NEAR(CalculateFrameDuration(120.0F, 60).count(), 16666667, 100);

  // 60 FPS animation on 240 Hz display -> multiplier 4, ~16.666 ms
  EXPECT_EQ(CalculateMultiplier(240.0F, 60), 4U);
  EXPECT_NEAR(CalculateFrameDuration(240.0F, 60).count(), 16666667, 100);

  // 60 FPS animation on 59.94 Hz display (NTSC drift prevention)
  EXPECT_EQ(CalculateMultiplier(59.94F, 60), 1U);
  EXPECT_NEAR(CalculateFrameDuration(59.94F, 60).count(), 16683350, 100);
}

TEST_F(EarlyBootAnimationTest, FindBestConfigSelectionLogic) {
  auto current_60hz = MakeConfig(1, 1920, 1080, 60, OutputType::kSdr);
  auto config_120hz = MakeConfig(2, 1920, 1080, 120, OutputType::kSdr);
  auto config_240hz = MakeConfig(3, 1920, 1080, 240, OutputType::kSdr);
  auto config_diff_res = MakeConfig(4, 3840, 2160, 120, OutputType::kSdr);
  auto config_hdr = MakeConfig(5, 1920, 1080, 120, OutputType::kHdr10);

  std::vector<HwcDisplayConfig> all_configs = {current_60hz, config_120hz,
                                               config_240hz, config_diff_res,
                                               config_hdr};

  // 1. Current config is 60 Hz -> selects highest refresh rate in group (240
  // Hz, id = 3)
  EXPECT_EQ(SelectBestConfig(&current_60hz, all_configs, 60.0F), 3);

  // 2. Current config is 75 Hz -> selects highest refresh rate in group (240
  // Hz, id = 3)
  auto current_75hz = MakeConfig(99, 1920, 1080, 75, OutputType::kSdr);
  EXPECT_EQ(SelectBestConfig(&current_75hz, all_configs, 60.0F), 3);

  // 3. Different resolution candidate (4K 120Hz) must NOT be selected for 1080p
  // panel
  std::vector<HwcDisplayConfig> diff_res_only = {current_75hz, config_diff_res};
  EXPECT_EQ(SelectBestConfig(&current_75hz, diff_res_only, 60.0F), 99);

  // 4. Different output type (HDR vs SDR) candidate must NOT be selected
  std::vector<HwcDisplayConfig> hdr_only = {current_75hz, config_hdr};
  EXPECT_EQ(SelectBestConfig(&current_75hz, hdr_only, 60.0F), 99);

  // 5. Pass 1: Prefer highest refresh rate within the SAME group (group 1)
  // even if another group (group 2) has a higher refresh rate
  auto cur_grp1_60hz = MakeConfig(10, 1920, 1080, 60, OutputType::kSdr,
                                  /*group_id=*/1);
  auto grp1_120hz = MakeConfig(11, 1920, 1080, 120, OutputType::kSdr,
                               /*group_id=*/1);
  auto grp2_240hz = MakeConfig(12, 1920, 1080, 240, OutputType::kSdr,
                               /*group_id=*/2);
  std::vector<HwcDisplayConfig> multi_group_configs = {cur_grp1_60hz,
                                                       grp1_120hz, grp2_240hz};
  EXPECT_EQ(SelectBestConfig(&cur_grp1_60hz, multi_group_configs, 60.0F), 11);
}

TEST_F(EarlyBootAnimationTest, ReadRawFrameValid) {
  AnimationHeader h{};
  std::memcpy(h.magic.data(), "RAWF", 4);
  h.width = 4;
  h.height = 4;
  h.fps = 60;
  h.num_frames = 1;
  h.format = DRM_FORMAT_ARGB8888;

  std::vector<uint8_t> frame_pixels(static_cast<size_t>(4) * 4 * 4, 0x5A);
  std::vector<uint8_t> file_buf;
  file_buf.resize(sizeof(h) + frame_pixels.size());
  std::memcpy(file_buf.data(), &h, sizeof(h));
  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
  std::memcpy(file_buf.data() + sizeof(h), frame_pixels.data(),
              frame_pixels.size());

  android::base::unique_fd fd = CreateSeekableFdWithData(file_buf.data(),
                                                         file_buf.size());
  ASSERT_TRUE(fd.ok());

  EXPECT_TRUE(ReadHeader(fd.get()));
  std::vector<uint8_t> out_buf(frame_pixels.size());
  EXPECT_TRUE(ReadFrame(fd.get(), frame_pixels.size(), out_buf));
  EXPECT_EQ(out_buf, frame_pixels);
}

#if HAS_LZ4
TEST_F(EarlyBootAnimationTest, DecompressAndWriteFrameLz4) {
  AnimationHeader h{};
  std::memcpy(h.magic.data(), "LZ4F", 4);
  h.width = 8;
  h.height = 8;
  h.fps = 60;
  h.num_frames = 1;
  h.format = DRM_FORMAT_ARGB8888;
  SetHeader(h);

  uint32_t bpp = 4;
  size_t raw_size = static_cast<size_t>(8) * 8 * bpp;
  std::vector<uint8_t> original_pixels(raw_size);
  for (size_t i = 0; i < raw_size; ++i) {
    original_pixels[i] = static_cast<uint8_t>(i & 0xFF);
  }

  std::vector<uint8_t> compressed_buf(
      LZ4_compressBound(static_cast<int>(raw_size)));
  // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
  int comp_size = LZ4_compress_default(reinterpret_cast<const char*>(
                                           original_pixels.data()),
                                       reinterpret_cast<char*>(
                                           compressed_buf.data()),
                                       static_cast<int>(raw_size),
                                       static_cast<int>(compressed_buf.size()));
  // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
  ASSERT_GT(comp_size, 0);
  compressed_buf.resize(comp_size);

  std::vector<uint8_t> mock_framebuffer(static_cast<size_t>(8) * (8 * bpp),
                                        0x00);
  android::base::unique_fd dummy_prime_fd(
      // NOLINTNEXTLINE(misc-include-cleaner)
      open("/dev/null", O_RDWR | O_CLOEXEC));
  ASSERT_TRUE(dummy_prime_fd.ok());
  SetMockBuffer(0, mock_framebuffer.data(), mock_framebuffer.size(), 8 * bpp,
                dummy_prime_fd.get());

  std::vector<uint8_t> decomp_scratch(raw_size);
  EXPECT_TRUE(DecompressAndWriteFrame(compressed_buf, comp_size, 0, bpp,
                                      decomp_scratch));
  EXPECT_EQ(mock_framebuffer, original_pixels);
}
#endif

TEST_F(EarlyBootAnimationTest, HandleFrameHoldImmediateCancellationOnStop) {
  AnimationHeader h{};
  std::memcpy(h.magic.data(), "RAWF", 4);
  h.width = 100;
  h.height = 100;
  h.fps = 60;
  h.num_frames = 10;
  h.format = DRM_FORMAT_ARGB8888;
  h.hold_frame = 0;
  h.hold_duration_ms = 5000;  // 5 seconds hold
  SetHeader(h);

  SetStateRunning();

  auto start_time = std::chrono::steady_clock::now();
  std::thread stopper([this]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    TriggerStop();
  });

  HandleFrameHold();
  stopper.join();
  auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - start_time)
                     .count();

  // Must cancel promptly within < 500ms rather than blocking for 5000ms
  EXPECT_LT(elapsed, 500);
}

TEST_F(EarlyBootAnimationTest, WaitForCompletionUnblocksOnStopOrCompleted) {
  SetStateRunning();
  auto start_time = std::chrono::steady_clock::now();
  std::thread stopper([this]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    TriggerStop();
  });

  WaitForCompletion();
  stopper.join();
  auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - start_time)
                     .count();
  EXPECT_LT(elapsed, 500);
}

TEST_F(EarlyBootAnimationTest, InitFailsWhenAnimationFileDoesNotExist) {
  ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path",
                               "/tmp/nonexistent_drm_hwcomposer_bootanim.raw");
  ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");
  HwcDisplay* display = CreatePrimaryDisplay();
  EXPECT_EQ(display->GetBootAnimationState(),
            HwcDisplay::BootAnimationState::kInactive);

  EXPECT_EQ(EarlyBootAnimation::CreateInstance(display), nullptr);
  EXPECT_EQ(display->GetBootAnimationState(),
            HwcDisplay::BootAnimationState::kInactive);
  EXPECT_FALSE(Properties::EarlyBootAnimationCompleted());
}

TEST_F(EarlyBootAnimationTest, InitFailsWhenHeaderIsInvalid) {
  TemporaryFile tf;
  AnimationHeader corrupt{};
  std::memcpy(corrupt.magic.data(), "BADM", 4);
  corrupt.width = 16;
  corrupt.height = 16;
  corrupt.fps = 60;
  corrupt.num_frames = 1;
  corrupt.format = DRM_FORMAT_ARGB8888;
  ASSERT_EQ(write(tf.fd, &corrupt, sizeof(corrupt)),
            static_cast<ssize_t>(sizeof(corrupt)));

  ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);
  EXPECT_EQ(EarlyBootAnimation::CreateInstance(nullptr), nullptr);
}

TEST_F(EarlyBootAnimationTest, CreateInstanceSucceedsWithValidRawfFile) {
  TemporaryFile tf;
  AnimationHeader valid{};
  std::memcpy(valid.magic.data(), "RAWF", 4);
  valid.width = 4;
  valid.height = 4;
  valid.fps = 60;
  valid.num_frames = 1;
  valid.format = DRM_FORMAT_ARGB8888;
  std::vector<uint8_t> pixels(static_cast<size_t>(4) * 4 * 4, 0x7F);
  ASSERT_EQ(write(tf.fd, &valid, sizeof(valid)),
            static_cast<ssize_t>(sizeof(valid)));
  ASSERT_EQ(write(tf.fd, pixels.data(), pixels.size()),
            static_cast<ssize_t>(pixels.size()));

  ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);
  ASSERT_TRUE(CreateAnimInstance(nullptr));
  EXPECT_FALSE(IsCompressed());
  EXPECT_EQ(GetHeader().width, 4U);
  EXPECT_EQ(GetHeader().height, 4U);
}

TEST_F(EarlyBootAnimationTest,
       StopTransitionsDisplayToCleanupOnlyWhenActive) {
  HwcDisplay* display = CreatePrimaryDisplay();

  // 1. When display is kInactive, Stop() must leave it kInactive.
  display->SetBootAnimationState(HwcDisplay::BootAnimationState::kInactive);
  RecreateAnim(display);
  TriggerStop();
  EXPECT_EQ(display->GetBootAnimationState(),
            HwcDisplay::BootAnimationState::kInactive);
  EXPECT_TRUE(Properties::EarlyBootAnimationCompleted());

  // 2. When display is kActive, Stop() transitions it to kCleanup.
  Properties::SetEarlyBootAnimationCompleted(false);
  display->SetBootAnimationState(HwcDisplay::BootAnimationState::kActive);
  RecreateAnim(display);
  TriggerStop();
  EXPECT_EQ(display->GetBootAnimationState(),
            HwcDisplay::BootAnimationState::kCleanup);
  EXPECT_TRUE(Properties::EarlyBootAnimationCompleted());

  // 3. When display is already kCleanup, Stop() leaves it kCleanup.
  Properties::SetEarlyBootAnimationCompleted(false);
  RecreateAnim(display);
  TriggerStop();
  EXPECT_EQ(display->GetBootAnimationState(),
            HwcDisplay::BootAnimationState::kCleanup);
  EXPECT_TRUE(Properties::EarlyBootAnimationCompleted());
}

TEST_F(EarlyBootAnimationTest, StartWithHeadlessDisplayFailsAndMarksCompleted) {
  TemporaryFile tf;
  AnimationHeader valid{};
  std::memcpy(valid.magic.data(), "RAWF", 4);
  valid.width = 4;
  valid.height = 4;
  valid.fps = 60;
  valid.num_frames = 1;
  valid.format = DRM_FORMAT_ARGB8888;
  std::vector<uint8_t> pixels(static_cast<size_t>(4) * 4 * 4, 0x7F);
  ASSERT_EQ(write(tf.fd, &valid, sizeof(valid)),
            static_cast<ssize_t>(sizeof(valid)));
  ASSERT_EQ(write(tf.fd, pixels.data(), pixels.size()),
            static_cast<ssize_t>(pixels.size()));

  ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);
  ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");

  HwcDisplay* display = CreatePrimaryDisplay();
  display->SetPipeline(nullptr);
  ASSERT_TRUE(display->IsInHeadlessMode());

  ASSERT_TRUE(CreateAnimInstance(display));
  EXPECT_FALSE(TriggerStart());
  EXPECT_EQ(display->GetBootAnimationState(),
            HwcDisplay::BootAnimationState::kInactive);
  EXPECT_TRUE(Properties::EarlyBootAnimationCompleted());
}

TEST_F(EarlyBootAnimationTest,
       CenteredWritePreservesPreFilledOpaqueBlackMargins) {
  AnimationHeader h{};
  std::memcpy(h.magic.data(), "RAWF", 4);
  h.width = 4;
  h.height = 4;
  h.fps = 60;
  h.num_frames = 1;
  h.format = DRM_FORMAT_ARGB8888;
  SetHeader(h);
  SetOffsets(2, 2);

  constexpr uint32_t kBpp = 4;
  constexpr uint32_t kDisplayW = 8;
  constexpr uint32_t kDisplayH = 8;
  constexpr uint32_t kOpaqueBlack = 0xFF000000U;
  constexpr uint32_t kAnimPixel = 0xFF112233U;

  std::vector<uint32_t> mock_framebuffer(static_cast<size_t>(kDisplayW) *
                                             kDisplayH,
                                         kOpaqueBlack);
  android::base::unique_fd dummy_prime_fd(
      // NOLINTNEXTLINE(misc-include-cleaner)
      open("/dev/null", O_RDWR | O_CLOEXEC));
  ASSERT_TRUE(dummy_prime_fd.ok());
  SetMockBuffer(0, mock_framebuffer.data(),
                mock_framebuffer.size() * sizeof(uint32_t), kDisplayW * kBpp,
                dummy_prime_fd.get());

  std::vector<uint8_t> frame_buf(static_cast<size_t>(h.width) * h.height *
                                 kBpp);
  for (size_t i = 0; i < static_cast<size_t>(h.width) * h.height; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    std::memcpy(frame_buf.data() + (i * sizeof(uint32_t)), &kAnimPixel,
                sizeof(uint32_t));
  }

  ASSERT_TRUE(WriteFrameToDmaBuf(frame_buf, 0, kBpp));

  for (uint32_t y = 0; y < kDisplayH; ++y) {
    for (uint32_t x = 0; x < kDisplayW; ++x) {
      const bool in_center = (x >= 2 && x < 6 && y >= 2 && y < 6);
      EXPECT_EQ(mock_framebuffer[(y * kDisplayW) + x],
                in_center ? kAnimPixel : kOpaqueBlack);
    }
  }
}

TEST_F(EarlyBootAnimationTest, FreeBuffersOnlyDestroysOwnedEarlyAnimLayer) {
  HwcDisplay* display = CreatePrimaryDisplay();
  RecreateAnim(display);

  constexpr ILayerId kFirstClientLayerId = 1;
  EXPECT_EQ(GetEarlyAnimLayerId(), std::numeric_limits<ILayerId>::max());
  EXPECT_NE(GetEarlyAnimLayerId(), kFirstClientLayerId);

  ASSERT_TRUE(display->CreateLayer(kFirstClientLayerId));
  ASSERT_TRUE(display->CreateLayer(GetEarlyAnimLayerId()));

  // When EarlyBootAnimation did not create kEarlyAnimLayerId itself,
  // FreeBuffers() must leave existing layers untouched.
  SetAnimLayerCreated(false);
  TriggerFreeBuffers();
  EXPECT_NE(display->get_layer(kFirstClientLayerId), nullptr);
  EXPECT_NE(display->get_layer(GetEarlyAnimLayerId()), nullptr);

  // When EarlyBootAnimation created kEarlyAnimLayerId, FreeBuffers() destroys
  // only kEarlyAnimLayerId and preserves client layers.
  SetAnimLayerCreated(true);
  TriggerFreeBuffers();
  EXPECT_NE(display->get_layer(kFirstClientLayerId), nullptr);
  EXPECT_EQ(display->get_layer(GetEarlyAnimLayerId()), nullptr);
}

TEST_F(EarlyBootAnimationTest,
       AllocateBuffersSetsFullRangeAndDeviceComposition) {
  HwcDisplay* display = CreatePrimaryDisplayWithPipeline(16, 16, 60);
  ASSERT_NE(display, nullptr);
  ASSERT_NE(display->GetCurrentConfig(), nullptr);
  RecreateAnim(display);

  AnimationHeader header{};
  std::memcpy(header.magic.data(), "RAWF", 4);
  header.width = 8;
  header.height = 8;
  header.fps = 60;
  header.num_frames = 1;
  header.format = DRM_FORMAT_ARGB8888;
  SetHeader(header);

  ASSERT_TRUE(
      TriggerAllocateBuffers(DRM_FORMAT_ARGB8888, display->GetCurrentConfig()));
  for (size_t i = 0; i < 2; ++i) {
    const HwcLayer* layer = GetBufferLayer(i);
    ASSERT_NE(layer, nullptr);
    const auto& layer_data = layer->GetLayerData();
    if (!layer_data.bi.has_value()) {
      FAIL();
    }
    EXPECT_EQ(layer_data.bi->sample_range, BufferSampleRange::kFullRange);
    EXPECT_EQ(layer_data.bi->blend_mode, BufferBlendMode::kNone);
    EXPECT_EQ(layer->GetSfType(), CompositionType::kDevice);
  }
  TriggerFreeBuffers();
}

TEST_F(
    EarlyBootAnimationTest,
    ValidateAndPresentFramePreservesFullRangeDataspaceWithoutTouchingClientLayer) {
  HwcDisplay* display = CreatePrimaryDisplayWithPipeline(16, 16, 60);
  ASSERT_NE(display, nullptr);
  ASSERT_NE(display->GetCurrentConfig(), nullptr);
  RecreateAnim(display);

  AnimationHeader header{};
  std::memcpy(header.magic.data(), "RAWF", 4);
  header.width = 8;
  header.height = 8;
  header.fps = 60;
  header.num_frames = 2;
  header.format = DRM_FORMAT_ARGB8888;
  SetHeader(header);

  ASSERT_TRUE(
      TriggerAllocateBuffers(DRM_FORMAT_ARGB8888, display->GetCurrentConfig()));

  // Simulate the kEarlyAnimLayerId layer created for staged composition (SDM /
  // Gralloc path) while leaving display->GetClientLayer() unpopulated.
  ASSERT_TRUE(display->CreateLayer(GetEarlyAnimLayerId()));
  SetAnimLayerCreated(true);
  HwcLayer* anim_layer = display->get_layer(GetEarlyAnimLayerId());
  ASSERT_NE(anim_layer, nullptr);
  anim_layer->SetLayerProperties({
      .blend_mode = BufferBlendMode::kNone,
      .sample_range = BufferSampleRange::kFullRange,
      .colorspace = HwcColorspace::kBt709,
      .transfer_func = TransferFunction::kSrgb,
      .composition_type = CompositionType::kDevice,
      .display_frame = DstRectInfo{.i_rect = IRect{.left = 0,
                                                   .top = 0,
                                                   .right = 16,
                                                   .bottom = 16}},
      .alpha = 1.0F,
      .source_crop = SrcRectInfo{.f_rect = FRect{.left = 0.0F,
                                                 .top = 0.0F,
                                                 .right = 16.0F,
                                                 .bottom = 16.0F}},
      .z_order = 0,
  });

  EXPECT_FALSE(display->GetClientLayer().GetLayerData().bi.has_value());

  ASSERT_TRUE(
      TriggerValidateAndPresentFrame(/*back_idx=*/0, /*frame_count=*/0));
  const auto& first_layer_data = anim_layer->GetLayerData();
  if (!first_layer_data.bi.has_value()) {
    FAIL();
  }
  EXPECT_EQ(first_layer_data.bi->sample_range, BufferSampleRange::kFullRange);
  EXPECT_EQ(first_layer_data.colorspace, HwcColorspace::kBt709);
  EXPECT_EQ(first_layer_data.transfer_func, TransferFunction::kSrgb);
  EXPECT_FALSE(display->GetClientLayer().GetLayerData().bi.has_value());

  ASSERT_TRUE(
      TriggerValidateAndPresentFrame(/*back_idx=*/1, /*frame_count=*/1));
  const auto& second_layer_data = anim_layer->GetLayerData();
  if (!second_layer_data.bi.has_value()) {
    FAIL();
  }
  EXPECT_EQ(second_layer_data.bi->sample_range, BufferSampleRange::kFullRange);
  EXPECT_FALSE(display->GetClientLayer().GetLayerData().bi.has_value());

  TriggerFreeBuffers();
}

TEST_F(EarlyBootAnimationTest,
       AllocateBuffersPreFillsOpaqueBlackAcrossFormats) {
  constexpr uint16_t kDisplayW = 8;
  constexpr uint16_t kDisplayH = 8;
  constexpr uint32_t kAnimW = 4;
  constexpr uint32_t kAnimH = 4;

  HwcDisplay* display = CreatePrimaryDisplayWithPipeline(kDisplayW, kDisplayH,
                                                         60);
  ASSERT_NE(display, nullptr);
  ASSERT_NE(display->GetCurrentConfig(), nullptr);
  // Seed backing dumb buffers with non-zero bytes before AllocateBuffers() so
  // zero-encoded opaque black formats (RGB565, RGB888) also fail if
  // FillOpaqueBlack() is skipped, while alpha formats fail if FillOpaqueBlack()
  // regresses to memset(..., 0, ...).
  SetDumbBufferFillByte(0x5AU);
  RecreateAnim(display);

  struct FormatTestCase {
    const char* name;
    uint32_t drm_format;
    uint32_t bytes_per_pixel;
    std::vector<uint8_t> expected_black;
    std::vector<uint8_t> anim_pixel;
  };

  const std::vector<FormatTestCase> test_cases = {
      {
          .name = "ARGB8888",
          .drm_format = DRM_FORMAT_ARGB8888,
          .bytes_per_pixel = 4,
          .expected_black = PixelBytes<uint32_t>(0xFF000000U),
          .anim_pixel = PixelBytes<uint32_t>(0xFF112233U),
      },
      {
          .name = "RGBA8888",
          .drm_format = DRM_FORMAT_RGBA8888,
          .bytes_per_pixel = 4,
          .expected_black = PixelBytes<uint32_t>(0x000000FFU),
          .anim_pixel = PixelBytes<uint32_t>(0x112233FFU),
      },
      {
          .name = "ARGB2101010",
          .drm_format = DRM_FORMAT_ARGB2101010,
          .bytes_per_pixel = 4,
          .expected_black = PixelBytes<uint32_t>(0xC0000000U),
          .anim_pixel = PixelBytes<uint32_t>(0xC0123456U),
      },
      {
          .name = "RGBA1010102",
          .drm_format = DRM_FORMAT_RGBA1010102,
          .bytes_per_pixel = 4,
          .expected_black = PixelBytes<uint32_t>(0x00000003U),
          .anim_pixel = PixelBytes<uint32_t>(0x12345603U),
      },
      {
          .name = "ABGR16161616F",
          .drm_format = DRM_FORMAT_ABGR16161616F,
          .bytes_per_pixel = 8,
          .expected_black = PixelBytes<uint64_t>(0x3C00000000000000ULL),
          .anim_pixel = PixelBytes<uint64_t>(0x3C00380034003000ULL),
      },
      {
          .name = "RGB565",
          .drm_format = DRM_FORMAT_RGB565,
          .bytes_per_pixel = 2,
          .expected_black = PixelBytes<uint16_t>(0x0000U),
          .anim_pixel = PixelBytes<uint16_t>(0xF81FU),
      },
      {
          .name = "RGB888",
          .drm_format = DRM_FORMAT_RGB888,
          .bytes_per_pixel = 3,
          .expected_black = {0x00U, 0x00U, 0x00U},
          .anim_pixel = {0x11U, 0x22U, 0x33U},
      },
  };

  for (const auto& tc : test_cases) {
    AnimationHeader header{};
    std::memcpy(header.magic.data(), "RAWF", 4);
    header.width = kAnimW;
    header.height = kAnimH;
    header.fps = 60;
    header.num_frames = 1;
    header.format = tc.drm_format;
    SetHeader(header);

    ASSERT_TRUE(
        TriggerAllocateBuffers(tc.drm_format, display->GetCurrentConfig()))
        << tc.name;

    const uint32_t expected_pitch = kDisplayW * tc.bytes_per_pixel;
    const size_t expected_size = static_cast<size_t>(expected_pitch) *
                                 kDisplayH;

    const std::vector<uint8_t> untouched_center(tc.bytes_per_pixel, 0x5AU);
    for (size_t buf_idx = 0; buf_idx < 2; ++buf_idx) {
      ASSERT_EQ(GetBufferPitch(buf_idx), expected_pitch) << tc.name;
      const std::vector<uint8_t> bytes = ReadBufferBytes(buf_idx);
      ASSERT_EQ(bytes.size(), expected_size) << tc.name;
      for (uint32_t y = 0; y < kDisplayH; ++y) {
        for (uint32_t x = 0; x < kDisplayW; ++x) {
          const bool in_center = (x >= 2 && x < 6 && y >= 2 && y < 6);
          const size_t pixel_offset = (static_cast<size_t>(y) *
                                       expected_pitch) +
                                      (static_cast<size_t>(x) *
                                       tc.bytes_per_pixel);
          std::vector<uint8_t> actual_pixel(tc.bytes_per_pixel);
          for (size_t b = 0; b < tc.bytes_per_pixel; ++b) {
            actual_pixel[b] = bytes[pixel_offset + b];
          }
          // Pre-fill must initialize margins while leaving the center region
          // untouched until WriteFrameToDmaBuf() writes Frame 0/1.
          EXPECT_EQ(actual_pixel,
                    in_center ? untouched_center : tc.expected_black)
              << tc.name << " buffer=" << buf_idx << " at (" << x << ", " << y
              << ")";
        }
      }
    }

    const size_t frame_pixels = static_cast<size_t>(kAnimW) * kAnimH;
    std::vector<uint8_t> frame_buf(frame_pixels * tc.bytes_per_pixel);
    for (size_t p = 0; p < frame_pixels; ++p) {
      for (size_t b = 0; b < tc.bytes_per_pixel; ++b) {
        frame_buf[(p * tc.bytes_per_pixel) + b] = tc.anim_pixel[b];
      }
    }

    ASSERT_TRUE(
        WriteFrameToDmaBuf(frame_buf, /*back_idx=*/0, tc.bytes_per_pixel))
        << tc.name;

    const std::vector<uint8_t> presented_bytes = ReadBufferBytes(/*idx=*/0);
    ASSERT_EQ(presented_bytes.size(), expected_size) << tc.name;
    for (uint32_t y = 0; y < kDisplayH; ++y) {
      for (uint32_t x = 0; x < kDisplayW; ++x) {
        const bool in_center = (x >= 2 && x < 6 && y >= 2 && y < 6);
        const size_t pixel_offset = (static_cast<size_t>(y) * expected_pitch) +
                                    (static_cast<size_t>(x) *
                                     tc.bytes_per_pixel);
        std::vector<uint8_t> actual_pixel(tc.bytes_per_pixel);
        for (size_t b = 0; b < tc.bytes_per_pixel; ++b) {
          actual_pixel[b] = presented_bytes[pixel_offset + b];
        }
        EXPECT_EQ(actual_pixel, in_center ? tc.anim_pixel : tc.expected_black)
            << tc.name << " after WriteFrameToDmaBuf at (" << x << ", " << y
            << ")";
      }
    }

    TriggerFreeBuffers();
  }
}

TEST_F(EarlyBootAnimationTest,
       ValidateAndPresentFrameTracksAndWaitsReleaseFencesAcrossSwap) {
  HwcDisplay* display = CreatePrimaryDisplayWithPipeline(16, 16, 60);
  ASSERT_NE(display, nullptr);
  ASSERT_NE(display->GetCurrentConfig(), nullptr);
  RecreateAnim(display);

  AnimationHeader header{};
  std::memcpy(header.magic.data(), "RAWF", 4);
  header.width = 8;
  header.height = 8;
  header.fps = 60;
  header.num_frames = 3;
  header.format = DRM_FORMAT_ARGB8888;
  SetHeader(header);

  ASSERT_TRUE(
      TriggerAllocateBuffers(DRM_FORMAT_ARGB8888, display->GetCurrentConfig()));

  ASSERT_TRUE(display->CreateLayer(GetEarlyAnimLayerId()));
  SetAnimLayerCreated(true);
  HwcLayer* anim_layer = display->get_layer(GetEarlyAnimLayerId());
  ASSERT_NE(anim_layer, nullptr);
  anim_layer->SetLayerProperties({
      .blend_mode = BufferBlendMode::kNone,
      .sample_range = BufferSampleRange::kFullRange,
      .colorspace = HwcColorspace::kBt709,
      .transfer_func = TransferFunction::kSrgb,
      .composition_type = CompositionType::kDevice,
      .display_frame = DstRectInfo{.i_rect = IRect{.left = 0,
                                                   .top = 0,
                                                   .right = 16,
                                                   .bottom = 16}},
      .alpha = 1.0F,
      .source_crop = SrcRectInfo{.f_rect = FRect{.left = 0.0F,
                                                 .top = 0.0F,
                                                 .right = 16.0F,
                                                 .bottom = 16.0F}},
      .z_order = 0,
  });

  std::vector<SharedFd> emitted_fences;
  GetFakeAtomicCommitSink()->SetExecuteCommitHook(
      [&](const std::vector<std::pair<AtomicStateManager*, AtomicCommitArgs>>&
              commit_args) {
        std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>> results;
        for (const auto& [manager, _] : commit_args) {
          SharedFd fence = MakeSharedFd(eventfd(1, 0));
          emitted_fences.push_back(fence);
          results.emplace_back(manager,
                               AtomicCommitResult{.present_fence = fence});
        }
        return CommitStatusOr<
            std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>>>(
            results);
      });

  // Frame 0 on buffer 0: no prior front buffer exists, so neither buffer
  // captures Frame 0's fence as a release fence.
  ASSERT_TRUE(
      TriggerValidateAndPresentFrame(/*back_idx=*/0, /*frame_count=*/0));
  ASSERT_EQ(emitted_fences.size(), 1U);
  EXPECT_EQ(GetFrontBufferIdx(), 0U);
  EXPECT_EQ(GetBufferReleaseFence(0), nullptr);
  EXPECT_EQ(GetBufferReleaseFence(1), nullptr);

  // Frame 1 on buffer 1: retires buffer 0, so buffer 0 receives Frame 1's
  // release fence while buffer 1 becomes the front buffer.
  ASSERT_TRUE(
      TriggerValidateAndPresentFrame(/*back_idx=*/1, /*frame_count=*/1));
  ASSERT_EQ(emitted_fences.size(), 2U);
  EXPECT_EQ(GetFrontBufferIdx(), 1U);
  EXPECT_EQ(GetBufferReleaseFence(0), emitted_fences[1]);
  EXPECT_EQ(GetBufferReleaseFence(1), nullptr);

  // Recycling buffer 0 with wait_for_recycle=true must wait on and consume
  // buffer 0's release fence.
  const std::vector<uint8_t> frame_buf(static_cast<size_t>(8) * 8 * 4, 0x3C);
  ASSERT_TRUE(WriteFrameToDmaBuf(frame_buf, /*back_idx=*/0,
                                 /*bytes_per_pixel=*/4,
                                 /*wait_for_recycle=*/true));
  EXPECT_EQ(GetBufferReleaseFence(0), nullptr);

  // Frame 2 on buffer 0: retires buffer 1 and FreeBuffers() clears state.
  ASSERT_TRUE(
      TriggerValidateAndPresentFrame(/*back_idx=*/0, /*frame_count=*/2));
  ASSERT_EQ(emitted_fences.size(), 3U);
  EXPECT_EQ(GetFrontBufferIdx(), 0U);
  EXPECT_EQ(GetBufferReleaseFence(1), emitted_fences[2]);

  GetFakeAtomicCommitSink()->SetExecuteCommitHook(nullptr);
  TriggerFreeBuffers();
  EXPECT_EQ(GetFrontBufferIdx(), std::nullopt);
  EXPECT_EQ(GetBufferReleaseFence(0), nullptr);
  EXPECT_EQ(GetBufferReleaseFence(1), nullptr);
}

TEST_F(EarlyBootAnimationTest,
       AllocateBuffersSkipsPreFillWhenAnimationMatchesDisplay) {
  constexpr uint16_t kDisplayW = 8;
  constexpr uint16_t kDisplayH = 8;
  constexpr uint32_t kBpp = 4;

  HwcDisplay* display = CreatePrimaryDisplayWithPipeline(kDisplayW, kDisplayH,
                                                         60);
  ASSERT_NE(display, nullptr);
  ASSERT_NE(display->GetCurrentConfig(), nullptr);
  SetDumbBufferFillByte(0x5AU);
  RecreateAnim(display);

  AnimationHeader header{};
  std::memcpy(header.magic.data(), "RAWF", 4);
  header.width = kDisplayW;
  header.height = kDisplayH;
  header.fps = 60;
  header.num_frames = 1;
  header.format = DRM_FORMAT_ARGB8888;
  SetHeader(header);

  ASSERT_TRUE(
      TriggerAllocateBuffers(DRM_FORMAT_ARGB8888, display->GetCurrentConfig()));

  const size_t expected_size = static_cast<size_t>(kDisplayW) * kDisplayH *
                               kBpp;
  const std::vector<uint8_t> expected_untouched(expected_size, 0x5AU);
  for (size_t buf_idx = 0; buf_idx < 2; ++buf_idx) {
    EXPECT_EQ(ReadBufferBytes(buf_idx), expected_untouched)
        << "buffer=" << buf_idx;
  }

  const std::vector<uint8_t> anim_pixel = PixelBytes<uint32_t>(0xFF112233U);
  std::vector<uint8_t> frame_buf(expected_size);
  for (size_t i = 0; i < static_cast<size_t>(kDisplayW) * kDisplayH; ++i) {
    for (size_t b = 0; b < kBpp; ++b) {
      frame_buf[(i * kBpp) + b] = anim_pixel[b];
    }
  }
  ASSERT_TRUE(WriteFrameToDmaBuf(frame_buf, /*back_idx=*/0, kBpp));
  EXPECT_EQ(ReadBufferBytes(/*idx=*/0), frame_buf);

  TriggerFreeBuffers();
}

TEST_F(EarlyBootAnimationTest,
       FillOpaqueBlackMarginsRespectsPaddedPitchAndAsymmetricMargins) {
  // 7x7 display with 4x4 centered animation yields asymmetric margins:
  // offset_x=1 (left=1, right=2) and offset_y=1 (top=1, bottom=2).
  constexpr uint32_t kDisplayW = 7;
  constexpr uint32_t kDisplayH = 7;
  constexpr uint32_t kAnimW = 4;
  constexpr uint32_t kAnimH = 4;
  constexpr uint32_t kOffX = (kDisplayW - kAnimW) / 2;
  constexpr uint32_t kOffY = (kDisplayH - kAnimH) / 2;
  constexpr uint32_t kPitch = 64;
  constexpr size_t kBufSize = static_cast<size_t>(kPitch) * kDisplayH;

  struct PaddedMarginCase {
    const char* name = nullptr;
    uint32_t drm_format = 0;
    uint32_t bytes_per_pixel = 0;
    std::vector<uint8_t> expected_black;
  };

  const std::vector<PaddedMarginCase> cases = {
      {
          .name = "ARGB8888",
          .drm_format = DRM_FORMAT_ARGB8888,
          .bytes_per_pixel = 4,
          .expected_black = PixelBytes<uint32_t>(0xFF000000U),
      },
      {
          .name = "ABGR16161616F",
          .drm_format = DRM_FORMAT_ABGR16161616F,
          .bytes_per_pixel = 8,
          .expected_black = PixelBytes<uint64_t>(0x3C00000000000000ULL),
      },
  };

  for (const auto& tc : cases) {
    AnimationHeader header{};
    header.width = kAnimW;
    header.height = kAnimH;
    header.format = tc.drm_format;
    SetHeader(header);
    SetOffsets(kOffX, kOffY);
    SetBufferPitch(0, kPitch);

    std::vector<uint8_t> buf(kBufSize, 0x5AU);
    TriggerFillOpaqueBlackMargins(buf.data(), buf.size(), /*idx=*/0, kDisplayW,
                                  kDisplayH, tc.drm_format);

    const std::vector<uint8_t> untouched_pixel(tc.bytes_per_pixel, 0x5AU);
    const size_t row_bytes = static_cast<size_t>(kDisplayW) *
                             tc.bytes_per_pixel;
    for (uint32_t y = 0; y < kDisplayH; ++y) {
      const size_t row_off = static_cast<size_t>(y) * kPitch;
      for (uint32_t x = 0; x < kDisplayW; ++x) {
        const bool in_center = (x >= kOffX && x < kOffX + kAnimW &&
                                y >= kOffY && y < kOffY + kAnimH);
        const size_t px_off = row_off +
                              (static_cast<size_t>(x) * tc.bytes_per_pixel);
        std::vector<uint8_t> actual(tc.bytes_per_pixel);
        for (size_t b = 0; b < tc.bytes_per_pixel; ++b) {
          actual[b] = buf[px_off + b];
        }
        EXPECT_EQ(actual, in_center ? untouched_pixel : tc.expected_black)
            << tc.name << " at (" << x << ", " << y << ")";
      }
      if (y >= kOffY && y < kOffY + kAnimH) {
        for (size_t b = row_bytes; b < kPitch; ++b) {
          EXPECT_EQ(buf[row_off + b], 0x5AU)
              << tc.name << " padding byte y=" << y << " b=" << b;
        }
      }
    }
  }
}

TEST_F(EarlyBootAnimationTest,
       ValidateAndPresentFrameSkipsClientFallbackAndRestoresDeviceType) {
  HwcDisplay* display = CreatePrimaryDisplayWithPipeline(16, 16, 60);
  ASSERT_NE(display, nullptr);
  ASSERT_NE(display->GetCurrentConfig(), nullptr);
  RecreateAnim(display);

  AnimationHeader header{};
  std::memcpy(header.magic.data(), "RAWF", 4);
  header.width = 8;
  header.height = 8;
  header.fps = 60;
  header.num_frames = 3;
  header.format = DRM_FORMAT_ARGB8888;
  SetHeader(header);

  ASSERT_TRUE(
      TriggerAllocateBuffers(DRM_FORMAT_ARGB8888, display->GetCurrentConfig()));

  ASSERT_TRUE(display->CreateLayer(GetEarlyAnimLayerId()));
  SetAnimLayerCreated(true);
  HwcLayer* anim_layer = display->get_layer(GetEarlyAnimLayerId());
  ASSERT_NE(anim_layer, nullptr);
  anim_layer->SetLayerProperties({
      .blend_mode = BufferBlendMode::kNone,
      .sample_range = BufferSampleRange::kFullRange,
      .colorspace = HwcColorspace::kBt709,
      .transfer_func = TransferFunction::kSrgb,
      .composition_type = CompositionType::kDevice,
      .display_frame = DstRectInfo{.i_rect = IRect{.left = 0,
                                                   .top = 0,
                                                   .right = 16,
                                                   .bottom = 16}},
      .alpha = 1.0F,
      .source_crop = SrcRectInfo{.f_rect = FRect{.left = 0.0F,
                                                 .top = 0.0F,
                                                 .right = 16.0F,
                                                 .bottom = 16.0F}},
      .z_order = 0,
  });

  ASSERT_TRUE(
      TriggerValidateAndPresentFrame(/*back_idx=*/0, /*frame_count=*/0));
  EXPECT_EQ(GetFrontBufferIdx(), 0U);
  EXPECT_EQ(anim_layer->GetSfType(), CompositionType::kDevice);

  // Trigger a CtmByGpu() fallback to kClient (simulating client setColorMode /
  // unpopulated client layers before executeCommands()).
  HalColorTransformMatrix offset_ctm = kIdentityMatrix;
  offset_ctm[14] = 0.25F;
  display->SetColorTransformMatrix(offset_ctm);
  ASSERT_TRUE(display->CtmByGpu());

  EXPECT_FALSE(
      TriggerValidateAndPresentFrame(/*back_idx=*/1, /*frame_count=*/1));
  EXPECT_EQ(anim_layer->GetValidatedType(), CompositionType::kClient);
  EXPECT_EQ(anim_layer->GetSfType(), CompositionType::kDevice);
  EXPECT_EQ(GetFrontBufferIdx(), 0U);
  EXPECT_EQ(GetBufferReleaseFence(0), nullptr);
  EXPECT_EQ(GetBufferReleaseFence(1), nullptr);

  // Once the fallback condition clears, the next frame must re-stage kDevice
  // and resume normal presentation.
  display->SetColorTransformMatrix(kIdentityMatrix);
  ASSERT_FALSE(display->CtmByGpu());

  ASSERT_TRUE(
      TriggerValidateAndPresentFrame(/*back_idx=*/1, /*frame_count=*/2));
  EXPECT_EQ(anim_layer->GetSfType(), CompositionType::kDevice);
  EXPECT_EQ(GetFrontBufferIdx(), 1U);

  TriggerFreeBuffers();
}

TEST_F(EarlyBootAnimationTest,
       BindDisplayLockedStartPresentAndStopSynchronizesViaDrmHwc) {
  AnimationHeader valid{};
  std::memcpy(valid.magic.data(), "RAWF", 4);
  valid.width = 4;
  valid.height = 4;
  valid.fps = 240;
  valid.num_frames = 3;
  valid.format = DRM_FORMAT_ARGB8888;
  std::vector<uint8_t> pixels(static_cast<size_t>(valid.width) * valid.height *
                                  4 * valid.num_frames,
                              0x5AU);

  TemporaryFile tf;
  ASSERT_EQ(write(tf.fd, &valid, sizeof(valid)),
            static_cast<ssize_t>(sizeof(valid)));
  ASSERT_EQ(write(tf.fd, pixels.data(), pixels.size()),
            static_cast<ssize_t>(pixels.size()));

  const ScopedTestProperty disable_on_bind("vendor.hwc.drm.bootanim.enable",
                                           "0");
  const ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");
  const ScopedTestProperty hold_prop("vendor.hwc.drm.early_boot_hold_ms", "0");
  const ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);

  // Provide 60Hz preferred and 120Hz candidate so Start() exercises SetConfig()
  // under the lock alongside PresentFrame() commits.
  HwcDisplay* display = CreateBoundPrimaryDisplayWithModes(
      {CreateFakeDrmMode(16, 16, 60, DRM_MODE_TYPE_PREFERRED, "16p60"),
       CreateFakeDrmMode(16, 16, 120, 0, "16p120")});
  ASSERT_NE(display, nullptr);

  size_t hook_commits = 0;
  std::atomic<size_t> commits_with_main_lock_held{0};
  GetFakeAtomicCommitSink()->SetExecuteCommitHook(
      [&](const std::vector<std::pair<AtomicStateManager*, AtomicCommitArgs>>&
              commit_args) {
        std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>> results;
        results.reserve(commit_args.size());
        for (const auto& [manager, _] : commit_args) {
          results.emplace_back(manager, AtomicCommitResult{});
        }
        ++hook_commits;
        bool main_lock_held = false;
        std::thread probe([&]() {
          const std::unique_lock<std::mutex>
              lock(GetStubHwc().GetResMan().GetMainLock(), std::try_to_lock);
          main_lock_held = !lock.owns_lock();
        });
        probe.join();
        if (main_lock_held) {
          ++commits_with_main_lock_held;
        }
        return CommitStatusOr<
            std::vector<std::pair<AtomicStateManager*, AtomicCommitResult>>>(
            results);
      });

  const ScopedTestProperty enable_prop("vendor.hwc.drm.bootanim.enable", "1");
  ASSERT_TRUE(CreateAnimInstance(display, &GetStubHwc()));
  ASSERT_TRUE(TriggerStart());

  // Exercise concurrent GetMutableDisplay() mutations (the ComposerClient lock
  // pattern) while playback locks GetMainLock() followed by displays_mutex_.
  constexpr ILayerId kClientLayerId = 1;
  std::thread binder_mutator([&]() {
    for (int i = 0; i < 10; ++i) {
      auto locked = GetStubHwc().GetMutableDisplay(kPrimaryDisplay);
      if (locked) {
        (void)locked->Get().CreateLayer(kClientLayerId);
        (void)locked->Get().DestroyLayer(kClientLayerId);
      }
    }
  });
  WaitForCompletion();
  binder_mutator.join();
  TriggerStop();
  GetFakeAtomicCommitSink()->SetExecuteCommitHook(nullptr);

  // Expect 1 SetConfig commit in Start() + 3 frame commits in PresentFrame().
  EXPECT_EQ(hook_commits, 4U);
  EXPECT_EQ(commits_with_main_lock_held.load(), 4U);
  EXPECT_EQ(display->GetBootAnimationState(),
            HwcDisplay::BootAnimationState::kCleanup);
  EXPECT_TRUE(Properties::EarlyBootAnimationCompleted());
}

TEST_F(EarlyBootAnimationTest, StartFailsWhenNonNullHwcLacksBoundDisplay) {
  AnimationHeader valid{};
  std::memcpy(valid.magic.data(), "RAWF", 4);
  valid.width = 4;
  valid.height = 4;
  valid.fps = 60;
  valid.num_frames = 1;
  valid.format = DRM_FORMAT_ARGB8888;
  std::vector<uint8_t> pixels(static_cast<size_t>(valid.width) * valid.height *
                                  4,
                              0x7FU);

  TemporaryFile tf;
  ASSERT_EQ(write(tf.fd, &valid, sizeof(valid)),
            static_cast<ssize_t>(sizeof(valid)));
  ASSERT_EQ(write(tf.fd, pixels.data(), pixels.size()),
            static_cast<ssize_t>(pixels.size()));

  const ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);
  const ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");

  HwcDisplay* standalone_display = nullptr;
  {
    const ScopedTestProperty disable_on_bind("vendor.hwc.drm.bootanim.enable",
                                             "0");
    const ScopedTestProperty exit_prop("service.bootanim.exit", "1");
    standalone_display = CreatePrimaryDisplayWithPipeline(16, 16, 60);
  }
  ASSERT_NE(standalone_display, nullptr);
  standalone_display->SetBootAnimationState(
      HwcDisplay::BootAnimationState::kActive);

  ASSERT_TRUE(CreateAnimInstance(standalone_display, &GetStubHwc()));
  EXPECT_FALSE(TriggerStart());
  // Start() must not mutate an unregistered display when lookup via DrmHwc
  // fails, while still marking early boot animation completed.
  EXPECT_EQ(standalone_display->GetBootAnimationState(),
            HwcDisplay::BootAnimationState::kActive);
  EXPECT_TRUE(Properties::EarlyBootAnimationCompleted());
}

TEST_F(EarlyBootAnimationTest, ResolutionSpecificPropertyPreferredOverBase) {
  TemporaryFile base_file;
  TemporaryFile res_file;
  ASSERT_TRUE(WriteRawAnimationFile(base_file, 4, 4, 1, 0x11));
  ASSERT_TRUE(WriteRawAnimationFile(res_file, 12, 8, 3, 0x22));

  const ScopedTestProperty disable_on_bind("vendor.hwc.drm.bootanim.enable",
                                           "0");
  const ScopedTestProperty base_prop("ro.vendor.hwc.bootanim.path",
                                     base_file.path);
  const ScopedTestProperty res_prop("ro.vendor.hwc.bootanim.path.32x24",
                                    res_file.path);

  HwcDisplay* display = CreatePrimaryDisplayWithPipeline(32, 24, 60);
  ASSERT_NE(display, nullptr);
  ASSERT_NE(display->GetCurrentConfig(), nullptr);

  ASSERT_TRUE(CreateAnimInstance(display));
  EXPECT_EQ(GetAnimationPath(), res_file.path);
  EXPECT_EQ(GetHeader().width, 12U);
  EXPECT_EQ(GetHeader().height, 8U);
  EXPECT_EQ(GetHeader().num_frames, 3U);
}

TEST_F(EarlyBootAnimationTest,
       ResolutionSpecificPropertyUsesPreferredConfigBeforeModeset) {
  TemporaryFile base_file;
  TemporaryFile res_file;
  ASSERT_TRUE(WriteRawAnimationFile(base_file, 4, 4, 1, 0x11));
  ASSERT_TRUE(WriteRawAnimationFile(res_file, 16, 12, 2, 0x33));

  const ScopedTestProperty disable_on_bind("vendor.hwc.drm.bootanim.enable",
                                           "0");
  const ScopedTestProperty base_prop("ro.vendor.hwc.bootanim.path",
                                     base_file.path);
  const ScopedTestProperty res_prop("ro.vendor.hwc.bootanim.path.40x30",
                                    res_file.path);

  HwcDisplay* display = CreatePrimaryDisplayWithPipeline(40, 30, 60);
  ASSERT_NE(display, nullptr);
  // Mirror HwcDisplay::Init(): RefreshConfigsFromConnector() resets
  // active_config_id_ = 0 while populating preferred_config_id.
  ASSERT_TRUE(display->RefreshConfigsFromConnector());
  ASSERT_EQ(display->GetCurrentConfig(), nullptr);
  ASSERT_NE(display->GetPreferredConfig(), nullptr);

  ASSERT_TRUE(CreateAnimInstance(display));
  EXPECT_EQ(GetAnimationPath(), res_file.path);
  EXPECT_EQ(GetHeader().width, 16U);
  EXPECT_EQ(GetHeader().height, 12U);
  EXPECT_EQ(GetHeader().num_frames, 2U);
}

TEST_F(EarlyBootAnimationTest,
       ResolutionSpecificPropertyPicksPreferredAmongMultipleModes) {
  TemporaryFile base_file;
  TemporaryFile large_file;
  TemporaryFile preferred_file;
  ASSERT_TRUE(WriteRawAnimationFile(base_file, 4, 4, 1, 0x11));
  ASSERT_TRUE(WriteRawAnimationFile(large_file, 20, 16, 4, 0x22));
  ASSERT_TRUE(WriteRawAnimationFile(preferred_file, 12, 8, 2, 0x33));

  const ScopedTestProperty disable_on_bind("vendor.hwc.drm.bootanim.enable",
                                           "0");
  const ScopedTestProperty base_prop("ro.vendor.hwc.bootanim.path",
                                     base_file.path);
  const ScopedTestProperty large_prop("ro.vendor.hwc.bootanim.path.64x48",
                                      large_file.path);
  const ScopedTestProperty preferred_prop("ro.vendor.hwc.bootanim.path.32x24",
                                          preferred_file.path);

  HwcDisplay* display = CreatePrimaryDisplayWithPipeline(
      {CreateFakeDrmMode(64, 48, 60, /*type=*/0, "64x48"),
       CreateFakeDrmMode(32, 24, 60, DRM_MODE_TYPE_PREFERRED, "32x24")});
  ASSERT_NE(display, nullptr);
  ASSERT_TRUE(display->RefreshConfigsFromConnector());
  ASSERT_EQ(display->GetCurrentConfig(), nullptr);
  ASSERT_NE(display->GetPreferredConfig(), nullptr);
  ASSERT_EQ(display->GetPreferredConfig()->mode.GetRawMode().hdisplay, 32U);
  ASSERT_EQ(display->GetPreferredConfig()->mode.GetRawMode().vdisplay, 24U);

  ASSERT_TRUE(CreateAnimInstance(display));
  EXPECT_EQ(GetAnimationPath(), preferred_file.path);
  EXPECT_EQ(GetHeader().width, 12U);
  EXPECT_EQ(GetHeader().height, 8U);
  EXPECT_EQ(GetHeader().num_frames, 2U);
}

TEST_F(EarlyBootAnimationTest, UnsetResolutionSpecificPropertyUsesBase) {
  TemporaryFile base_file;
  TemporaryFile suffixed_file;
  ASSERT_TRUE(WriteRawAnimationFile(base_file, 6, 6, 2, 0x44));
  ASSERT_TRUE(WriteRawAnimationFile(suffixed_file, 12, 8, 3, 0x22));

  const ScopedTestProperty disable_on_bind("vendor.hwc.drm.bootanim.enable",
                                           "0");
  const ScopedTestProperty base_prop("ro.vendor.hwc.bootanim.path",
                                     base_file.path);
  const ScopedTestProperty unset_res_prop("ro.vendor.hwc.bootanim.path.32x24",
                                          "");

  HwcDisplay* display = CreatePrimaryDisplayWithPipeline(32, 24, 60);
  ASSERT_NE(display, nullptr);

  ASSERT_TRUE(CreateAnimInstance(display));
  EXPECT_EQ(GetAnimationPath(), base_file.path);
  EXPECT_EQ(GetHeader().width, 6U);
  EXPECT_EQ(GetHeader().height, 6U);
  EXPECT_EQ(GetHeader().num_frames, 2U);
}

TEST_F(EarlyBootAnimationTest, OtherResolutionPropertyIgnored) {
  TemporaryFile base_file;
  TemporaryFile other_res_file;
  ASSERT_TRUE(WriteRawAnimationFile(base_file, 6, 6, 2, 0x44));
  ASSERT_TRUE(WriteRawAnimationFile(other_res_file, 16, 12, 4, 0x66));

  const ScopedTestProperty disable_on_bind("vendor.hwc.drm.bootanim.enable",
                                           "0");
  const ScopedTestProperty base_prop("ro.vendor.hwc.bootanim.path",
                                     base_file.path);
  const ScopedTestProperty other_res_prop("ro.vendor.hwc.bootanim.path.64x48",
                                          other_res_file.path);

  HwcDisplay* display = CreatePrimaryDisplayWithPipeline(32, 24, 60);
  ASSERT_NE(display, nullptr);

  ASSERT_TRUE(CreateAnimInstance(display));
  EXPECT_EQ(GetAnimationPath(), base_file.path);
  EXPECT_EQ(GetHeader().width, 6U);
  EXPECT_EQ(GetHeader().height, 6U);
  EXPECT_EQ(GetHeader().num_frames, 2U);
}

TEST_F(EarlyBootAnimationTest,
       MissingResolutionSpecificFileFailsInitWithoutFallback) {
  TemporaryFile base_file;
  ASSERT_TRUE(WriteRawAnimationFile(base_file, 6, 6, 2, 0x44));
  const std::string missing_res_path = std::string(base_file.path) + ".missing";

  const ScopedTestProperty disable_on_bind("vendor.hwc.drm.bootanim.enable",
                                           "0");
  const ScopedTestProperty base_prop("ro.vendor.hwc.bootanim.path",
                                     base_file.path);
  const ScopedTestProperty res_prop("ro.vendor.hwc.bootanim.path.32x24",
                                    missing_res_path.c_str());

  HwcDisplay* display = CreatePrimaryDisplayWithPipeline(32, 24, 60);
  ASSERT_NE(display, nullptr);

  EXPECT_FALSE(CreateAnimInstance(display));
}

TEST_F(EarlyBootAnimationTest, FirstFrameHoldIsAdditiveWithFrameDuration) {
  AnimationHeader hdr{};
  std::memcpy(hdr.magic.data(), "RAWF", 4);
  hdr.width = 4;
  hdr.height = 4;
  hdr.fps = 20;
  hdr.num_frames = 1;
  hdr.format = DRM_FORMAT_ARGB8888;
  std::vector<uint8_t> pixels(static_cast<size_t>(hdr.width) * hdr.height * 4,
                              0x5AU);

  TemporaryFile tf;
  ASSERT_EQ(write(tf.fd, &hdr, sizeof(hdr)), static_cast<ssize_t>(sizeof(hdr)));
  ASSERT_EQ(write(tf.fd, pixels.data(), pixels.size()),
            static_cast<ssize_t>(pixels.size()));

  const ScopedTestProperty disable_on_bind("vendor.hwc.drm.bootanim.enable",
                                           "0");
  const ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");
  const ScopedTestProperty hold_prop("vendor.hwc.drm.early_boot_hold_ms", "40");
  const ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);

  HwcDisplay* display = CreateBoundPrimaryDisplayWithModes(
      {CreateFakeDrmMode(16, 16, 20, DRM_MODE_TYPE_PREFERRED, "16p20")});
  ASSERT_NE(display, nullptr);

  ASSERT_TRUE(CreateAnimInstance(display, &GetStubHwc()));
  const auto start = std::chrono::steady_clock::now();
  ASSERT_TRUE(TriggerStart());
  WaitForCompletion();
  const auto elapsed = std::chrono::steady_clock::now() - start;
  TriggerStop();

  // 20 Hz frame duration (50ms) + 40ms first-frame hold = 90ms expected.
  // Before the fix, holds <= frame_duration_ were swallowed into 50ms.
  EXPECT_GE(elapsed, std::chrono::milliseconds(80));
}

TEST_F(EarlyBootAnimationTest,
       ProgrammableFrameHoldIsAdditiveWithFrameDuration) {
  AnimationHeader hdr{};
  std::memcpy(hdr.magic.data(), "RAWF", 4);
  hdr.width = 4;
  hdr.height = 4;
  hdr.fps = 20;
  hdr.num_frames = 1;
  hdr.format = DRM_FORMAT_ARGB8888;
  hdr.hold_frame = 0;
  hdr.hold_duration_ms = 40;
  std::vector<uint8_t> pixels(static_cast<size_t>(hdr.width) * hdr.height * 4,
                              0x5AU);

  TemporaryFile tf;
  ASSERT_EQ(write(tf.fd, &hdr, sizeof(hdr)), static_cast<ssize_t>(sizeof(hdr)));
  ASSERT_EQ(write(tf.fd, pixels.data(), pixels.size()),
            static_cast<ssize_t>(pixels.size()));

  const ScopedTestProperty disable_on_bind("vendor.hwc.drm.bootanim.enable",
                                           "0");
  const ScopedTestProperty completed_prop("vendor.hwc.bootanim.completed", "0");
  const ScopedTestProperty hold_prop("vendor.hwc.drm.early_boot_hold_ms", "0");
  const ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path", tf.path);

  HwcDisplay* display = CreateBoundPrimaryDisplayWithModes(
      {CreateFakeDrmMode(16, 16, 20, DRM_MODE_TYPE_PREFERRED, "16p20")});
  ASSERT_NE(display, nullptr);

  ASSERT_TRUE(CreateAnimInstance(display, &GetStubHwc()));
  const auto start = std::chrono::steady_clock::now();
  ASSERT_TRUE(TriggerStart());
  WaitForCompletion();
  const auto elapsed = std::chrono::steady_clock::now() - start;
  TriggerStop();

  // 20 Hz frame duration (50ms) + 40ms programmable hold = 90ms expected.
  EXPECT_GE(elapsed, std::chrono::milliseconds(80));
}

#if HAS_LIBDISPLAY_INFO
TEST_F(EarlyBootAnimationTest,
       PanelSpecificHoldOverridesBoardDefaultAndLegacy) {
  TemporaryFile anim_file;
  ASSERT_TRUE(WriteRawAnimationFile(anim_file, 4, 4, 1, 0x11));

  const ScopedTestProperty disable_on_bind("vendor.hwc.drm.bootanim.enable",
                                           "0");
  const ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path",
                                     anim_file.path);
  const ScopedTestProperty legacy_prop("debug.hwc.early_boot_hold_ms", "600");
  const ScopedTestProperty board_prop("vendor.hwc.drm.early_boot_hold_ms",
                                      "800");
  const ScopedTestProperty
      panel_prop("vendor.hwc.drm.early_boot_hold_ms.boe_0de4", "250");

  HwcDisplay* display = CreatePrimaryDisplayWithEdid(32, 24, 60,
                                                     MakeTestEdid("BOE",
                                                                  0x0DE4));
  ASSERT_NE(display, nullptr);

  ASSERT_TRUE(CreateAnimInstance(display));
  EXPECT_EQ(GetFirstFrameHoldMs(), 250);
}

TEST_F(EarlyBootAnimationTest,
       PanelSpecificHoldZeroOverridesNonZeroBoardDefault) {
  TemporaryFile anim_file;
  ASSERT_TRUE(WriteRawAnimationFile(anim_file, 4, 4, 1, 0x11));

  const ScopedTestProperty disable_on_bind("vendor.hwc.drm.bootanim.enable",
                                           "0");
  const ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path",
                                     anim_file.path);
  const ScopedTestProperty board_prop("vendor.hwc.drm.early_boot_hold_ms",
                                      "800");
  const ScopedTestProperty
      panel_prop("vendor.hwc.drm.early_boot_hold_ms.sdc_4217", "0");

  HwcDisplay* display = CreatePrimaryDisplayWithEdid(32, 24, 60,
                                                     MakeTestEdid("SDC",
                                                                  0x4217));
  ASSERT_NE(display, nullptr);

  ASSERT_TRUE(CreateAnimInstance(display));
  EXPECT_EQ(GetFirstFrameHoldMs(), 0);
}

TEST_F(EarlyBootAnimationTest, UnsetPanelSpecificHoldFallsBackThroughChain) {
  TemporaryFile anim_file;
  ASSERT_TRUE(WriteRawAnimationFile(anim_file, 4, 4, 1, 0x11));

  const ScopedTestProperty disable_on_bind("vendor.hwc.drm.bootanim.enable",
                                           "0");
  const ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path",
                                     anim_file.path);
  const ScopedTestProperty
      unset_panel_prop("vendor.hwc.drm.early_boot_hold_ms.sdc_4217", "");

  HwcDisplay* display = CreatePrimaryDisplayWithEdid(32, 24, 60,
                                                     MakeTestEdid("SDC",
                                                                  0x4217));
  ASSERT_NE(display, nullptr);

  {
    const ScopedTestProperty legacy_prop("debug.hwc.early_boot_hold_ms", "500");
    const ScopedTestProperty board_prop("vendor.hwc.drm.early_boot_hold_ms",
                                        "700");
    ASSERT_TRUE(CreateAnimInstance(display));
    EXPECT_EQ(GetFirstFrameHoldMs(), 700);
  }
  {
    const ScopedTestProperty legacy_prop("debug.hwc.early_boot_hold_ms", "500");
    const ScopedTestProperty board_prop("vendor.hwc.drm.early_boot_hold_ms",
                                        "");
    ASSERT_TRUE(CreateAnimInstance(display));
    EXPECT_EQ(GetFirstFrameHoldMs(), 500);
  }
  {
    const ScopedTestProperty legacy_prop("debug.hwc.early_boot_hold_ms", "");
    const ScopedTestProperty board_prop("vendor.hwc.drm.early_boot_hold_ms",
                                        "");
    ASSERT_TRUE(CreateAnimInstance(display));
    EXPECT_EQ(GetFirstFrameHoldMs(), 1000);
  }
}
#endif  // HAS_LIBDISPLAY_INFO

TEST_F(EarlyBootAnimationTest, MissingEdidFallsBackToBoardDefaultHold) {
  TemporaryFile anim_file;
  ASSERT_TRUE(WriteRawAnimationFile(anim_file, 4, 4, 1, 0x11));

  const ScopedTestProperty disable_on_bind("vendor.hwc.drm.bootanim.enable",
                                           "0");
  const ScopedTestProperty path_prop("ro.vendor.hwc.bootanim.path",
                                     anim_file.path);
  const ScopedTestProperty board_prop("vendor.hwc.drm.early_boot_hold_ms",
                                      "450");
  const ScopedTestProperty
      panel_prop("vendor.hwc.drm.early_boot_hold_ms.sdc_4217", "150");

  HwcDisplay* display = CreatePrimaryDisplayWithPipeline(32, 24, 60);
  ASSERT_NE(display, nullptr);

  ASSERT_TRUE(CreateAnimInstance(display));
  EXPECT_EQ(GetFirstFrameHoldMs(), 450);
}
// NOLINTEND(readability-magic-numbers)

}  // namespace android::drm_hwcomposer
