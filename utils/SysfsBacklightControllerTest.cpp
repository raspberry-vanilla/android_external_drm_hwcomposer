/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include <gtest/gtest.h>

#include <android-base/file.h>
#include <linux/fb.h>

#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "utils/BacklightController.h"
#include "utils/BacklightFileInterface.h"
#include "utils/ColorUtil.h"
#include "utils/SysfsBacklightController.h"
#include "utils/TestUtils.h"
#include "utils/fd.h"

namespace android::drm_hwcomposer {

class SysfsBacklightFileInterfaceFake {
 public:
  SysfsBacklightFileInterfaceFake(std::string path, std::string power_val,
                                  std::string max_brightness_val,
                                  std::string brightness_val,
                                  std::string scale_val)
      : path_(std::move(path)),
        power_val_(std::move(power_val)),
        max_brightness_val_(std::move(max_brightness_val)),
        brightness_val_(std::move(brightness_val)),
        scale_val_(std::move(scale_val)) {
  }

  ~SysfsBacklightFileInterfaceFake() = default;

  bool ReadFileToString(const std::string &path, std::string *content,
                        bool /* follow_symlinks */) {
    std::scoped_lock lock(mutex_);
    std::filesystem::path fs_path(path);
    std::filesystem::path file = fs_path.filename().string();
    if (file == "bl_power") {
      *content = power_val_;
    } else if (file == "max_brightness") {
      *content = max_brightness_val_;
    } else if (file == "brightness") {
      *content = brightness_val_;
    } else if (file == "scale") {
      *content = scale_val_;
    } else {
      return false;
    }
    return true;
  }

  bool WriteStringToFile(const std::string &content, const std::string &path,
                         bool /* follow_symlinks */) {
    std::unique_lock lock(mutex_);
    std::filesystem::path fs_path(path);
    std::filesystem::path file = fs_path.filename().string();
    if (file == "bl_power") {
      power_val_ = content;
    } else if (file == "brightness") {
      if (block_writes_) {
        write_entered_ = true;
        cv_.notify_all();
        cv_.wait(lock, [this]() { return !block_writes_; });
      }
      brightness_val_ = content;
      brightness_history_.push_back(content);
    } else {
      return false;
    }
    return true;
  }

  void SetBlockWrites(bool block) {
    std::scoped_lock lock(mutex_);
    block_writes_ = block;
    if (!block) {
      write_entered_ = false;
    }
    cv_.notify_all();
  }

  void WaitUntilWriteBlocked() {
    std::unique_lock lock(mutex_);
    cv_.wait(lock, [this]() { return write_entered_; });
  }

  std::string Path() const {
    return path_;
  }
  std::string PowerVal() const {
    std::scoped_lock lock(mutex_);
    return power_val_;
  }
  std::string MaxBrightnessVal() const {
    std::scoped_lock lock(mutex_);
    return max_brightness_val_;
  }
  std::string BrightnessVal() const {
    std::scoped_lock lock(mutex_);
    return brightness_val_;
  }
  std::vector<std::string> BrightnessHistory() const {
    std::scoped_lock lock(mutex_);
    return brightness_history_;
  }
  std::string ScaleVal() const {
    std::scoped_lock lock(mutex_);
    return scale_val_;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  bool block_writes_ = false;
  bool write_entered_ = false;
  std::string path_;
  std::string power_val_;
  std::string max_brightness_val_;
  std::string brightness_val_;
  std::vector<std::string> brightness_history_;
  std::string scale_val_;
};

class TestBacklightFileInterface : public BacklightFileInterface {
 public:
  explicit TestBacklightFileInterface(
      std::shared_ptr<SysfsBacklightFileInterfaceFake> fake)
      : fake_(std::move(fake)) {
  }

  bool ReadFileToString(const std::string &path,
                        std::string *content) override {
    if (fake_) {
      return fake_->ReadFileToString(path, content, false);
    }
    return false;
  }

  bool WriteStringToFile(const std::string &content,
                         const std::string &path) override {
    if (fake_) {
      return fake_->WriteStringToFile(content, path, false);
    }
    return false;
  }

 private:
  std::shared_ptr<SysfsBacklightFileInterfaceFake> fake_;
};

struct TestSysfsBacklightController {
  TestSysfsBacklightController(
      const std::string &name, bool powered, int max_brightness, int brightness,
      bool hw_handles_encoding,
      SysfsBacklightController::FenceWaitFn fence_wait = nullptr) {
    std::string path = "/sys/class/backlight/" + name;

    fake = std::make_shared<
        SysfsBacklightFileInterfaceFake>(path,
                                         powered
                                             ? std::to_string(FB_BLANK_UNBLANK)
                                             : std::to_string(
                                                   FB_BLANK_POWERDOWN),
                                         std::to_string(max_brightness),
                                         std::to_string(brightness),
                                         hw_handles_encoding ? "linear"
                                                             : "non-linear");

    bl = SysfsBacklightController::
        CreateInstanceFromName(name,
                               std::make_unique<TestBacklightFileInterface>(
                                   fake),
                               std::move(fence_wait));
  }

  std::unique_ptr<SysfsBacklightController> bl;
  std::shared_ptr<SysfsBacklightFileInterfaceFake> fake;
};

class SysfsBacklightControllerTest : public ::testing::Test {};

// Turn on the backlight.
TEST_F(SysfsBacklightControllerTest, TurnOnBacklight) {
  static constexpr int kMaxBrightness = 4096;
  TestSysfsBacklightController bl = TestSysfsBacklightController("bl-0", false,
                                                                 kMaxBrightness,
                                                                 0, true);
  ASSERT_NE(bl.bl, nullptr);
  ASSERT_NE(bl.fake, nullptr);

  EXPECT_TRUE(bl.bl->SetBrightness(1.0F));
  bl.bl->Flush();
  EXPECT_EQ(bl.fake->PowerVal(), std::to_string(FB_BLANK_UNBLANK));
  EXPECT_EQ(bl.fake->BrightnessVal(), bl.fake->MaxBrightnessVal());
}

// Turn off the backlight.
TEST_F(SysfsBacklightControllerTest, TurnOffBacklight) {
  static constexpr int kMaxBrightness = 4096;
  TestSysfsBacklightController bl = TestSysfsBacklightController("bl-0", true,
                                                                 kMaxBrightness,
                                                                 kMaxBrightness,
                                                                 true);
  ASSERT_NE(bl.bl, nullptr);
  ASSERT_NE(bl.fake, nullptr);

  EXPECT_TRUE(bl.bl->SetBrightness(std::nullopt));
  bl.bl->Flush();
  EXPECT_EQ(bl.fake->PowerVal(), std::to_string(FB_BLANK_POWERDOWN));
}

// Cycle the backlight on/off/on.
TEST_F(SysfsBacklightControllerTest, CycleBacklight) {
  static constexpr int kMaxBrightness = 4096;
  TestSysfsBacklightController bl = TestSysfsBacklightController("bl-0", false,
                                                                 kMaxBrightness,
                                                                 0, true);
  ASSERT_NE(bl.bl, nullptr);
  ASSERT_NE(bl.fake, nullptr);

  // On
  EXPECT_TRUE(bl.bl->SetBrightness(1.0F));
  bl.bl->Flush();
  EXPECT_EQ(bl.fake->PowerVal(), std::to_string(FB_BLANK_UNBLANK));

  // Off
  EXPECT_TRUE(bl.bl->SetBrightness(std::nullopt));
  bl.bl->Flush();
  EXPECT_EQ(bl.fake->PowerVal(), std::to_string(FB_BLANK_POWERDOWN));

  // On
  EXPECT_TRUE(bl.bl->SetBrightness(1.0F));
  bl.bl->Flush();
  EXPECT_EQ(bl.fake->PowerVal(), std::to_string(FB_BLANK_UNBLANK));
}

// Turn on the backlight.
TEST_F(SysfsBacklightControllerTest, TurnOnBacklightWithMinBrightness) {
  static constexpr int kMaxBrightness = 4096;
  static constexpr int kBrightness = 100;
  TestSysfsBacklightController bl = TestSysfsBacklightController("bl-0", false,
                                                                 kMaxBrightness,
                                                                 kBrightness,
                                                                 true);
  ASSERT_NE(bl.bl, nullptr);
  ASSERT_NE(bl.fake, nullptr);

  EXPECT_TRUE(bl.bl->SetBrightness(0.0F));
  bl.bl->Flush();
  EXPECT_EQ(bl.fake->PowerVal(), std::to_string(FB_BLANK_UNBLANK));
  EXPECT_EQ(bl.fake->BrightnessVal(), "1");
}

// Reduce the brightness to zero, but remain powered.
TEST_F(SysfsBacklightControllerTest, UpdateToZeroBrightness) {
  static constexpr int kMaxBrightness = 4096;
  static constexpr int kBrightness = 100;
  TestSysfsBacklightController bl = TestSysfsBacklightController("bl-0", true,
                                                                 kMaxBrightness,
                                                                 kBrightness,
                                                                 true);
  ASSERT_NE(bl.bl, nullptr);
  ASSERT_NE(bl.fake, nullptr);

  EXPECT_TRUE(bl.bl->SetBrightness(0.0F));
  bl.bl->Flush();
  EXPECT_EQ(bl.fake->PowerVal(), std::to_string(FB_BLANK_UNBLANK));
  EXPECT_EQ(bl.fake->BrightnessVal(), "1");
}

// If the hardware handles encoding (scale: linear), the Linear brightness
// values should be passed through.
TEST_F(SysfsBacklightControllerTest, SmartHardware) {
  static constexpr int kMaxBrightness = 10000;
  TestSysfsBacklightController bl = TestSysfsBacklightController("bl-0", true,
                                                                 kMaxBrightness,
                                                                 0, true);
  ASSERT_NE(bl.bl, nullptr);
  ASSERT_NE(bl.fake, nullptr);

  static constexpr int kStepNum = 100;
  // Being lazy, make kMaxBrightness evenly divisible by kStepNum to make the
  // loop easy.
  EXPECT_EQ(kMaxBrightness % kStepNum, 0);

  int step_size = kMaxBrightness / kStepNum;
  for (int i = 0; i <= kMaxBrightness; i += step_size) {
    EXPECT_TRUE(bl.bl->SetBrightness(static_cast<float>(i) / kMaxBrightness));
    bl.bl->Flush();
    EXPECT_NEAR(std::stoi(bl.fake->BrightnessVal()), i, 1);
  }
}

// If the hardware is "passthrough" (scale: non-linear), the Linear brightness
// values should be converted to HLG signal using the OETF.
TEST_F(SysfsBacklightControllerTest, PassthroughHardware) {
  static constexpr int kMaxBrightness = 10000;
  TestSysfsBacklightController bl = TestSysfsBacklightController("bl-0", true,
                                                                 kMaxBrightness,
                                                                 0, false);
  ASSERT_NE(bl.bl, nullptr);
  ASSERT_NE(bl.fake, nullptr);

  static constexpr int kStepNum = 100;
  // Being lazy, make kMaxBrightness evenly divisible by kStepNum to make the
  // loop easy.
  EXPECT_EQ(kMaxBrightness % kStepNum, 0);

  int step_size = kMaxBrightness / kStepNum;
  for (int i = 0; i <= kMaxBrightness; i += step_size) {
    float brightness = static_cast<float>(i) / kMaxBrightness;
    EXPECT_TRUE(bl.bl->SetBrightness(brightness));
    bl.bl->Flush();
    float expected = BacklightController::HlgOetf(brightness) * kMaxBrightness;
    EXPECT_NEAR(std::stoi(bl.fake->BrightnessVal()), static_cast<int>(expected),
                1);
  }
}

// Brightness values less than 0 should be rejected.
TEST_F(SysfsBacklightControllerTest, NegativeBrightness) {
  static constexpr int kMaxBrightness = 10000;
  TestSysfsBacklightController bl = TestSysfsBacklightController("bl-0", true,
                                                                 kMaxBrightness,
                                                                 0, false);
  ASSERT_NE(bl.bl, nullptr);
  ASSERT_NE(bl.fake, nullptr);
  EXPECT_FALSE(bl.bl->SetBrightness(-1.0F));
}

// Brightness values greater than 1 should be rejected.
TEST_F(SysfsBacklightControllerTest, OverflowBrightness) {
  static constexpr int kMaxBrightness = 10000;
  TestSysfsBacklightController bl = TestSysfsBacklightController("bl-0", true,
                                                                 kMaxBrightness,
                                                                 0, false);
  ASSERT_NE(bl.bl, nullptr);
  ASSERT_NE(bl.fake, nullptr);
  EXPECT_FALSE(bl.bl->SetBrightness(2.0F));
}

TEST_F(SysfsBacklightControllerTest,
       SetBrightnessWithMinDisplayBrightnessClamping) {
  static constexpr int kMaxBrightness = 10000;
  TestSysfsBacklightController bl = TestSysfsBacklightController("bl-0", true,
                                                                 kMaxBrightness,
                                                                 0, true);
  ASSERT_NE(bl.bl, nullptr);
  ASSERT_NE(bl.fake, nullptr);

  ScopedTestProperty prop("vendor.hwc.drm.min_display_brightness", "0.1");
  EXPECT_TRUE(bl.bl->SetBrightness(ColorUtil::ScaleBrightnessIfNeeded(0.0F)));
  bl.bl->Flush();
  // 0.0F scaled to 0.1F -> 1 + (10000 - 1) * 0.1 = 1000
  EXPECT_EQ(bl.fake->BrightnessVal(), "1000");
}

TEST_F(SysfsBacklightControllerTest,
       SetBrightnessWithScaledBrightnessRangeNoopWhenMinZero) {
  static constexpr int kMaxBrightness = 10000;
  TestSysfsBacklightController bl = TestSysfsBacklightController("bl-0", true,
                                                                 kMaxBrightness,
                                                                 0, true);
  ASSERT_NE(bl.bl, nullptr);
  ASSERT_NE(bl.fake, nullptr);

  ScopedTestProperty
      scale_prop("vendor.hwc.drm.scale_brightness_range_to_min_brightness",
                 "true");

  EXPECT_TRUE(bl.bl->SetBrightness(ColorUtil::ScaleBrightnessIfNeeded(0.0F)));
  bl.bl->Flush();
  EXPECT_EQ(bl.fake->BrightnessVal(), "1");
}

TEST_F(SysfsBacklightControllerTest,
       SetBrightnessWithScaledBrightnessRangeNonZeroAtZero) {
  static constexpr int kMaxBrightness = 10000;
  TestSysfsBacklightController bl = TestSysfsBacklightController("bl-0", true,
                                                                 kMaxBrightness,
                                                                 0, true);
  ASSERT_NE(bl.bl, nullptr);
  ASSERT_NE(bl.fake, nullptr);

  ScopedTestProperty min_prop("vendor.hwc.drm.min_display_brightness", "0.1");
  ScopedTestProperty
      scale_prop("vendor.hwc.drm.scale_brightness_range_to_min_brightness",
                 "true");

  EXPECT_TRUE(bl.bl->SetBrightness(ColorUtil::ScaleBrightnessIfNeeded(0.0F)));
  bl.bl->Flush();
  // 0.0F scaled to 0.1F -> 1 + (10000 - 1) * 0.1 = 1000
  EXPECT_EQ(bl.fake->BrightnessVal(), "1000");
}

TEST_F(SysfsBacklightControllerTest,
       SetBrightnessWithScaledBrightnessRangeCalculatesExpectedScale) {
  static constexpr int kMaxBrightness = 10000;
  TestSysfsBacklightController bl = TestSysfsBacklightController("bl-0", true,
                                                                 kMaxBrightness,
                                                                 0, true);
  ASSERT_NE(bl.bl, nullptr);
  ASSERT_NE(bl.fake, nullptr);

  ScopedTestProperty min_prop("vendor.hwc.drm.min_display_brightness", "0.1");
  ScopedTestProperty
      scale_prop("vendor.hwc.drm.scale_brightness_range_to_min_brightness",
                 "true");

  EXPECT_TRUE(bl.bl->SetBrightness(ColorUtil::ScaleBrightnessIfNeeded(0.5F)));
  bl.bl->Flush();
  // 0.5F scaled to 0.55F -> 1 + (10000 - 1) * 0.55 = 5500
  EXPECT_EQ(bl.fake->BrightnessVal(), "5500");
}

TEST_F(SysfsBacklightControllerTest,
       CoalescesIntermediateUpdatesWhileSysfsWriteBlocked) {
  static constexpr int kMaxBrightness = 10000;
  static constexpr float kInitialBrightness = 0.1F;
  static constexpr float kIntermediateBrightness1 = 0.25F;
  static constexpr float kIntermediateBrightness2 = 0.5F;
  static constexpr float kFinalBrightness = 0.75F;
  TestSysfsBacklightController bl = TestSysfsBacklightController("bl-0", true,
                                                                 kMaxBrightness,
                                                                 0, true);
  ASSERT_NE(bl.bl, nullptr);
  ASSERT_NE(bl.fake, nullptr);

  bl.fake->SetBlockWrites(true);
  EXPECT_TRUE(bl.bl->SetBrightness(kInitialBrightness));
  bl.fake->WaitUntilWriteBlocked();

  // Enqueue multiple updates while the worker thread is blocked in sysfs I/O;
  // callers return without blocking and only the latest value is written next.
  EXPECT_TRUE(bl.bl->SetBrightness(kIntermediateBrightness1));
  EXPECT_TRUE(bl.bl->SetBrightness(kIntermediateBrightness2));
  EXPECT_TRUE(bl.bl->SetBrightness(kFinalBrightness));

  bl.fake->SetBlockWrites(false);
  bl.bl->Flush();

  const auto history = bl.fake->BrightnessHistory();
  ASSERT_EQ(history.size(), 2U);
  EXPECT_EQ(history[0], "1000");
  EXPECT_EQ(history[1], "7500");
}

namespace {

struct BlockingFenceWait {
  std::mutex mutex;
  std::condition_variable cv;
  bool entered = false;
  bool released = false;
  int waited_fd = -1;

  SysfsBacklightController::FenceWaitFn Callback() {
    return [this](int fd, int /*timeout_ms*/) {
      std::unique_lock lock(mutex);
      waited_fd = fd;
      entered = true;
      cv.notify_all();
      cv.wait(lock, [this]() { return released; });
      return 0;
    };
  }

  void WaitUntilEntered() {
    std::unique_lock lock(mutex);
    cv.wait(lock, [this]() { return entered; });
  }

  void Release() {
    {
      std::scoped_lock lock(mutex);
      released = true;
    }
    cv.notify_all();
  }
};

SharedFd MakeDummyFence() {
  TemporaryFile tf;
  return MakeSharedFd(tf.release());
}

}  // namespace

TEST_F(SysfsBacklightControllerTest, WaitsForPresentFenceBeforeWritingSysfs) {
  static constexpr int kMaxBrightness = 10000;
  static constexpr float kTargetBrightness = 0.5F;
  BlockingFenceWait waiter;
  TestSysfsBacklightController bl("bl-0", true, kMaxBrightness, 0, true,
                                  waiter.Callback());
  ASSERT_NE(bl.bl, nullptr);
  ASSERT_NE(bl.fake, nullptr);

  SharedFd fence = MakeDummyFence();
  ASSERT_TRUE(fence);

  EXPECT_TRUE(bl.bl->SetBrightness(kTargetBrightness, fence));
  waiter.WaitUntilEntered();
  EXPECT_EQ(waiter.waited_fd, *fence);
  EXPECT_EQ(bl.fake->BrightnessVal(), "0");

  waiter.Release();
  bl.bl->Flush();
  EXPECT_EQ(bl.fake->BrightnessVal(), "5000");
}

TEST_F(SysfsBacklightControllerTest,
       DropsStaleRequestSupersededWhileWaitingOnPresentFence) {
  static constexpr int kMaxBrightness = 10000;
  static constexpr float kStaleBrightness = 0.25F;
  static constexpr float kLatestBrightness = 0.75F;
  BlockingFenceWait waiter;
  TestSysfsBacklightController bl("bl-0", true, kMaxBrightness, 0, true,
                                  waiter.Callback());
  ASSERT_NE(bl.bl, nullptr);
  ASSERT_NE(bl.fake, nullptr);

  SharedFd fence = MakeDummyFence();
  ASSERT_TRUE(fence);

  EXPECT_TRUE(bl.bl->SetBrightness(kStaleBrightness, fence));
  waiter.WaitUntilEntered();
  EXPECT_TRUE(bl.bl->SetBrightness(kLatestBrightness));

  waiter.Release();
  bl.bl->Flush();
  const auto history = bl.fake->BrightnessHistory();
  ASSERT_EQ(history.size(), 1U);
  EXPECT_EQ(history[0], "7500");
}

TEST_F(SysfsBacklightControllerTest,
       AppliesBrightnessWhenPresentFenceWaitFails) {
  static constexpr int kMaxBrightness = 10000;
  static constexpr float kTargetBrightness = 0.5F;
  TestSysfsBacklightController bl("bl-0", true, kMaxBrightness, 0, true,
                                  [](int /*fd*/, int /*timeout_ms*/) {
                                    return -1;
                                  });
  ASSERT_NE(bl.bl, nullptr);
  ASSERT_NE(bl.fake, nullptr);

  SharedFd fence = MakeDummyFence();
  ASSERT_TRUE(fence);

  EXPECT_TRUE(bl.bl->SetBrightness(kTargetBrightness, fence));
  bl.bl->Flush();
  EXPECT_EQ(bl.fake->BrightnessVal(), "5000");
}

}  // namespace android::drm_hwcomposer
