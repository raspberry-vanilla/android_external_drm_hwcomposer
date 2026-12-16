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

#define ATRACE_TAG ATRACE_TAG_GRAPHICS

#include "EarlyBootAnimation.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <cutils/native_handle.h>
#include <cutils/trace.h>  // IWYU pragma: keep
#include <drm_fourcc.h>
#include <fcntl.h>         // IWYU pragma: keep
#include <linux/dma-buf.h>
#if HAS_LZ4
#include <lz4.h>
#endif
#include <sync/sync.h>
#include <sys/ioctl.h>  // IWYU pragma: keep
#include <sys/mman.h>   // IWYU pragma: keep
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <utils/Errors.h>
#include <utils/Trace.h>  // IWYU pragma: keep
#include <xf86drm.h>      // IWYU pragma: keep

#ifdef __BIONIC__
#include <ui/GraphicBuffer.h>
#include <ui/GraphicBufferAllocator.h>
#include <ui/GraphicBufferMapper.h>
#include <ui/PixelFormat.h>
#include <ui/Rect.h>
#endif

#include "bufferinfo/BufferInfo.h"
#include "bufferinfo/BufferInfoGetter.h"
#include "bufferinfo/GrallocBufferCache.h"
#include "compositor/DisplayInfo.h"
#include "compositor/LayerData.h"
#include "compositor/LayerToPlaneJoiningPlan.h"
#include "drm/AtomicStateManager.h"
#include "drm/CommitStatus.h"
#include "drm/DrmDevice.h"
#include "drm/DrmDisplayPipeline.h"
#include "drm/DrmFbImporter.h"
#include "drm/DrmHwc.h"
#include "drm/ResourceManager.h"
#include "hwc/HwcDisplay.h"
#include "hwc/HwcDisplayConfigs.h"
#include "hwc/HwcLayer.h"
#include "utils/ColorUtil.h"
#include "utils/EdidWrapper.h"
#include "utils/fd.h"
#include "utils/log.h"
#include "utils/properties.h"

namespace android::drm_hwcomposer {

namespace {

void WaitForFence(const SharedFd& fence, const char* context) {
  if (!fence || *fence < 0) {
    return;
  }
  constexpr int kFenceTimeoutMs = 500;
  const int sync_err = sync_wait(*fence, kFenceTimeoutMs);
  if (sync_err != 0) {
    ALOGE("EarlyBootAnimation: %s sync_wait(fd=%i) failed: %d (errno=%d)",
          context, *fence, sync_err, errno);
  }
}

#ifdef __BIONIC__
class DeferredGrallocBufferCleanup {
 public:
  DeferredGrallocBufferCleanup(BufferInfo bi,
                               std::shared_ptr<IDrmFbIdHandle> fb_id_handle,
                               buffer_handle_t gralloc_handle)
      : bi_(std::move(bi)),
        fb_id_handle_(std::move(fb_id_handle)),
        gralloc_handle_(gralloc_handle) {
  }

  ~DeferredGrallocBufferCleanup() {
    bi_ = {};
    fb_id_handle_.reset();
    if (gralloc_handle_ != nullptr) {
      android::GraphicBufferAllocator::get().free(gralloc_handle_);
    }
  }

  DeferredGrallocBufferCleanup(const DeferredGrallocBufferCleanup&) = delete;
  DeferredGrallocBufferCleanup& operator=(const DeferredGrallocBufferCleanup&) =
      delete;

 private:
  BufferInfo bi_;
  std::shared_ptr<IDrmFbIdHandle> fb_id_handle_;
  buffer_handle_t gralloc_handle_ = nullptr;
};
#endif

class ScopedGraphicBufferLock {
 public:
#ifdef __BIONIC__
  ScopedGraphicBufferLock(buffer_handle_t handle, uint32_t width,
                          uint32_t height, int fence_fd = -1)
      : handle_(handle) {
    if (handle_ != nullptr) {
      android::Rect bounds(static_cast<int32_t>(width),
                           static_cast<int32_t>(height));
      status_ = android::GraphicBufferMapper::get()
                    .lockAsync(handle_,
                               android::GraphicBuffer::USAGE_SW_WRITE_OFTEN,
                               bounds, &vaddr_, fence_fd);
    } else if (fence_fd >= 0) {
      close(fence_fd);
    }
  }

  ~ScopedGraphicBufferLock() {
    if (handle_ != nullptr && status_ == android::OK) {
      android::GraphicBufferMapper::get().unlock(handle_);
    }
  }
#else
  ScopedGraphicBufferLock(buffer_handle_t /*handle*/, uint32_t /*width*/,
                          uint32_t /*height*/, int fence_fd = -1) {
    if (fence_fd >= 0) {
      close(fence_fd);
    }
  }
#endif

  ScopedGraphicBufferLock(const ScopedGraphicBufferLock&) = delete;
  ScopedGraphicBufferLock& operator=(const ScopedGraphicBufferLock&) = delete;

  [[nodiscard]] status_t Status() const {
    return status_;
  }
  [[nodiscard]] void* Vaddr() const {
    return vaddr_;
  }

 private:
#ifdef __BIONIC__
  buffer_handle_t handle_ = nullptr;
#endif
  status_t status_ = android::UNKNOWN_ERROR;
  void* vaddr_ = nullptr;
};

#ifdef __BIONIC__
std::optional<android::PixelFormat> DrmFormatToPixelFormat(
    uint32_t drm_format) {
  switch (drm_format) {
    case DRM_FORMAT_ABGR8888:
      return android::PIXEL_FORMAT_RGBA_8888;
    case DRM_FORMAT_XBGR8888:
      return android::PIXEL_FORMAT_RGBX_8888;
    case DRM_FORMAT_ARGB8888:
    case DRM_FORMAT_XRGB8888:
      return android::PIXEL_FORMAT_BGRA_8888;
    case DRM_FORMAT_BGR888:
      return android::PIXEL_FORMAT_RGB_888;
    case DRM_FORMAT_RGB565:
      return android::PIXEL_FORMAT_RGB_565;
    case DRM_FORMAT_ABGR2101010:
    case DRM_FORMAT_XBGR2101010:
      return android::PIXEL_FORMAT_RGBA_1010102;
    case DRM_FORMAT_ABGR16161616F:
    case DRM_FORMAT_XBGR16161616F:
      return android::PIXEL_FORMAT_RGBA_FP16;
    default:
      return std::nullopt;
  }
}
#endif

constexpr double kNanosecondsPerSecond = 1e9;
constexpr uint32_t kOpaqueBlackArgb8888 = 0xFF000000U;
constexpr uint32_t kOpaqueBlackRgba8888 = 0x000000FFU;
constexpr uint32_t kOpaqueBlackArgb2101010 = 0xC0000000U;
constexpr uint32_t kOpaqueBlackRgba1010102 = 0x00000003U;

template <typename PixelT>
void FillPixelPattern(void* dst, size_t size_bytes, PixelT pixel_value) {
  const size_t num_pixels = size_bytes / sizeof(PixelT);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  if ((reinterpret_cast<uintptr_t>(dst) % alignof(PixelT)) == 0) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    auto* pixels = reinterpret_cast<PixelT*>(dst);
    std::fill_n(pixels, num_pixels, pixel_value);
  } else {
    auto* out = static_cast<uint8_t*>(dst);
    for (size_t i = 0; i < num_pixels; ++i) {
      // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
      std::memcpy(out + (i * sizeof(PixelT)), &pixel_value, sizeof(PixelT));
    }
  }
  const size_t rem = size_bytes % sizeof(PixelT);
  if (rem > 0) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    std::memset(static_cast<uint8_t*>(dst) + (num_pixels * sizeof(PixelT)), 0,
                rem);
  }
}

void FillOpaqueBlack(void* dst, size_t size_bytes, uint32_t drm_format) {
  if (dst == nullptr || size_bytes == 0) {
    return;
  }
  uint32_t black_pixel = kOpaqueBlackArgb8888;
  switch (drm_format) {
    case DRM_FORMAT_RGB565:
    case DRM_FORMAT_BGR565:
    case DRM_FORMAT_RGB888:
    case DRM_FORMAT_BGR888:
      std::memset(dst, 0, size_bytes);
      return;
    case DRM_FORMAT_ABGR16161616F:
    case DRM_FORMAT_XBGR16161616F: {
      constexpr uint64_t kOpaqueBlackAbgrFp16 = 0x3C00000000000000ULL;
      FillPixelPattern(dst, size_bytes, kOpaqueBlackAbgrFp16);
      return;
    }
    case DRM_FORMAT_RGBA8888:
    case DRM_FORMAT_BGRA8888:
      black_pixel = kOpaqueBlackRgba8888;
      break;
    case DRM_FORMAT_ARGB2101010:
    case DRM_FORMAT_ABGR2101010:
    case DRM_FORMAT_XRGB2101010:
    case DRM_FORMAT_XBGR2101010:
      black_pixel = kOpaqueBlackArgb2101010;
      break;
    case DRM_FORMAT_RGBA1010102:
    case DRM_FORMAT_BGRA1010102:
    case DRM_FORMAT_RGBX1010102:
    case DRM_FORMAT_BGRX1010102:
      black_pixel = kOpaqueBlackRgba1010102;
      break;
    default:
      black_pixel = kOpaqueBlackArgb8888;
      break;
  }
  FillPixelPattern(dst, size_bytes, black_pixel);
}

template <typename Fn>
bool WithLockedDisplay(HwcDisplay* display, DrmHwc* hwc, Fn&& fn) {
  if (display == nullptr) {
    return false;
  }
  if (hwc == nullptr) {
    return std::forward<Fn>(fn)(*display);
  }
  std::scoped_lock main_lock(hwc->GetResMan().GetMainLock());
  auto locked_display = hwc->GetMutableDisplay(display->GetHandle());
  if (!locked_display) {
    ALOGE("EarlyBootAnimation: Display %" PRIu64 " is not registered",
          display->GetHandle());
    return false;
  }
  if (&locked_display->Get() != display) {
    ALOGE("EarlyBootAnimation: Display %" PRIu64 " pointer mismatch",
          display->GetHandle());
    return false;
  }
  return std::forward<Fn>(fn)(locked_display->Get());
}

std::string GetPanelIdForDisplay(const HwcDisplay* display) {
  if (display == nullptr || display->GetEdid() == nullptr) {
    return {};
  }
  const auto info = display->GetEdid()->GetVendorProductInfo();
  constexpr size_t kPnpIdLength = 3;
  constexpr size_t kProductHexSuffixLength = 5;
  constexpr size_t kProductHexBufferSize = 8;
  if (info.manufacturer.size() != kPnpIdLength) {
    return {};
  }
  std::string panel_id;
  panel_id.reserve(kPnpIdLength + kProductHexSuffixLength);
  for (char ch : info.manufacturer) {
    const auto uch = static_cast<unsigned char>(ch);
    if (std::isalnum(uch) == 0) {
      return {};
    }
    panel_id.push_back(static_cast<char>(std::tolower(uch)));
  }
  std::array<char, kProductHexBufferSize> prod_hex{};
  std::snprintf(prod_hex.data(), prod_hex.size(), "_%04x",
                static_cast<unsigned int>(info.product_code));
  panel_id.append(prod_hex.data());
  return panel_id;
}

std::string GetAnimationPathForDisplay(const HwcDisplay* display) {
  if (display == nullptr) {
    return Properties::EarlyBootAnimationPath();
  }
  const HwcDisplayConfig* config = display->GetCurrentConfig();
  if (config == nullptr) {
    config = display->GetPreferredConfig();
  }
  if (config == nullptr) {
    return Properties::EarlyBootAnimationPath();
  }
  return Properties::EarlyBootAnimationPath(config->mode.GetRawMode().hdisplay,
                                            config->mode.GetRawMode().vdisplay);
}

int GetHoldMsForDisplay(const HwcDisplay* display) {
  const std::string panel_id = GetPanelIdForDisplay(display);
  const int hold_ms = std::max(0,
                               Properties::EarlyBootAnimationHoldMs(panel_id));
  if (!panel_id.empty()) {
    ALOGD("EarlyBootAnimation: Resolved hold_ms=%d for panel %s", hold_ms,
          panel_id.c_str());
  } else {
    ALOGD("EarlyBootAnimation: Resolved hold_ms=%d (no panel EDID)", hold_ms);
  }
  return hold_ms;
}

}  // namespace

std::unique_ptr<EarlyBootAnimation> EarlyBootAnimation::CreateInstance(
    HwcDisplay* display, DrmHwc* hwc) {
  auto anim = std::unique_ptr<EarlyBootAnimation>(
      new EarlyBootAnimation(display, hwc));
  if (!anim->Init()) {
    return nullptr;
  }
  return anim;
}

EarlyBootAnimation::EarlyBootAnimation(HwcDisplay* display, DrmHwc* hwc)
    : display_(display),
      hwc_(hwc),
      animation_path_(GetAnimationPathForDisplay(display)),
      first_frame_hold_ms_(GetHoldMsForDisplay(display)) {
}

EarlyBootAnimation::~EarlyBootAnimation() {
  if (state_ != AnimationState::kStopped) {
    Stop();
  }
}

uint32_t EarlyBootAnimation::CalculateMultiplier(float vrefresh,
                                                 uint32_t anim_fps) {
  if (vrefresh > static_cast<float>(anim_fps) && anim_fps > 0) {
    return std::max(1U, static_cast<uint32_t>(std::round(
                            vrefresh / static_cast<float>(anim_fps))));
  }
  return 1U;
}

std::chrono::nanoseconds EarlyBootAnimation::CalculateFrameDuration(
    float vrefresh, uint32_t anim_fps) {
  uint32_t multiplier = CalculateMultiplier(vrefresh, anim_fps);
  if (vrefresh > 0.0F) {
    return std::chrono::nanoseconds(static_cast<uint64_t>(
        std::round((kNanosecondsPerSecond * static_cast<double>(multiplier)) /
                   static_cast<double>(vrefresh))));
  }
  return std::chrono::nanoseconds(static_cast<uint64_t>(kNanosecondsPerSecond) /
                                  std::max(1U, anim_fps));
}

bool EarlyBootAnimation::Init() {
  UniqueFd fd = MakeUniqueFd(
      // NOLINTNEXTLINE(misc-include-cleaner)
      open(animation_path_.c_str(), O_RDONLY | O_CLOEXEC));
  if (!fd) {
    ALOGE("EarlyBootAnimation: Failed to open %s (errno=%d)",
          animation_path_.c_str(), errno);
    return false;
  }

  if (!ReadHeader(*fd)) {
    return false;
  }

  if (compressed_ && !ReadIndexTable(*fd)) {
    return false;
  }

  fd_ = std::move(fd);
  return true;
}

bool EarlyBootAnimation::Start() {
  if (state_ != AnimationState::kStopped || !fd_) {
    ALOGE("EarlyBootAnimation: Animation already started or not initialized");
    Stop();
    return false;
  }

  if (display_ == nullptr) {
    ALOGE("EarlyBootAnimation: No display configured");
    Stop();
    return false;
  }

  float vrefresh = 0.0F;
  const bool initialized = WithLockedDisplay(
      display_, hwc_, [this, &vrefresh](HwcDisplay& display) -> bool {
        if (display.IsInHeadlessMode()) {
          ALOGE("EarlyBootAnimation: No display configured");
          return false;
        }

        display.SetBootAnimationState(HwcDisplay::BootAnimationState::kActive);
        // Power on display pipeline before config selection so early frames
        // are actively scanned out to panel.
        display.SetPowerMode(HwcDisplay::PowerMode::kOn);
        const auto brightness_nits = static_cast<float>(
            Properties::EarlyBootAnimationBrightnessNits());
        const float max_lum = display.GetMaxLuminance();
        const float brightness = std::clamp(brightness_nits / max_lum,
                                            kMinBrightness, kMaxBrightness);
        display.SetBrightness(brightness);
        display.SetBrightnessNits(brightness_nits);
        const HwcDisplayConfig* current_config = display.GetCurrentConfig();
        if (current_config == nullptr) {
          ALOGE("EarlyBootAnimation: No current display config");
          return false;
        }
        ConfigId best_config_id = SelectBestConfig(current_config,
                                                   display.GetDisplayConfigs(),
                                                   static_cast<float>(
                                                       header_.fps));

        ALOGD("EarlyBootAnimation: Existing config is %u (%ux%u @ %.2f Hz)",
              current_config->id, current_config->mode.GetRawMode().hdisplay,
              current_config->mode.GetRawMode().vdisplay,
              current_config->mode.GetVRefresh());
        if (best_config_id != current_config->id) {
          const auto set_config_err = display.SetConfig(best_config_id);
          if (set_config_err != HwcDisplay::ConfigError::kNone) {
            ALOGW(
                "EarlyBootAnimation: Failed to switch to config %u, continuing "
                "with config %u: err=%d",
                best_config_id, current_config->id,
                static_cast<int>(set_config_err));
          } else {
            current_config = display.GetCurrentConfig();
            if (current_config == nullptr) {
              ALOGE(
                  "EarlyBootAnimation: No current display config after "
                  "SetConfig");
              return false;
            }
            ALOGD("EarlyBootAnimation: New config is %u (%ux%u @ %.2f Hz)",
                  current_config->id,
                  current_config->mode.GetRawMode().hdisplay,
                  current_config->mode.GetRawMode().vdisplay,
                  current_config->mode.GetVRefresh());
          }
        }

        // Match sleep duration to the panel's actual refresh rate to avoid
        // clock drift (e.g. 59.94Hz), and use multiplier for high refresh
        // panels (e.g. 120Hz).
        vrefresh = current_config->mode.GetVRefresh();
        frame_duration_ = CalculateFrameDuration(vrefresh, header_.fps);

        if (!AllocateBuffers(header_.format, current_config)) {
          ALOGE("EarlyBootAnimation: Failed to allocate buffers");
          return false;
        }
        return true;
      });
  if (!initialized) {
    Stop();
    return false;
  }

  float effective_fps = (frame_duration_.count() > 0)
                            ? static_cast<float>(
                                  kNanosecondsPerSecond /
                                  static_cast<double>(frame_duration_.count()))
                            : static_cast<float>(header_.fps);
  ALOGD(
      "EarlyBootAnimation: Starting: %ux%u @ %.2f FPS (panel %.2f Hz, anim %u "
      "FPS), %u frames, format 0x%08x",
      header_.width, header_.height, effective_fps, vrefresh, header_.fps,
      header_.num_frames, static_cast<uint32_t>(header_.format));

  SetAnimationState(AnimationState::kRunning);
  thread_ = std::thread(&EarlyBootAnimation::Loop, this, std::move(fd_));
  return true;
}

bool EarlyBootAnimation::ReadIndexTable(int fd) {
  const size_t index_table_offset = sizeof(AnimationHeader);
  size_t table_size = header_.num_frames * sizeof(uint32_t);
  frame_data_offset_ = index_table_offset + table_size;

  if (lseek(fd, static_cast<off_t>(index_table_offset), SEEK_SET) ==
      static_cast<off_t>(-1)) {
    ALOGE("EarlyBootAnimation: Failed to seek to index table");
    return false;
  }

  frame_sizes_.resize(header_.num_frames);
  if (read(fd, frame_sizes_.data(), table_size) !=
      static_cast<ssize_t>(table_size)) {
    ALOGE("EarlyBootAnimation: Failed to read index table data");
    frame_sizes_.clear();
    return false;
  }

  static constexpr uint32_t kBitsPerByte = 8U;
  uint32_t bytes_per_pixel = BufferInfoGetter::DrmFormatToBpp(header_.format) /
                             kBitsPerByte;
  if (bytes_per_pixel == 0) {
    frame_sizes_.clear();
    return false;
  }
  size_t max_uncompressed = static_cast<size_t>(header_.width) *
                            header_.height * bytes_per_pixel;
#if HAS_LZ4
  size_t max_allowed_compressed = LZ4_compressBound(
      static_cast<int>(max_uncompressed));
#else
  size_t max_allowed_compressed = max_uncompressed;
#endif

  // Precompute cumulative frame offsets for O(1) seeking during playback.
  frame_offsets_.resize(header_.num_frames);
  uint64_t current_offset = frame_data_offset_;
  for (uint32_t i = 0; i < header_.num_frames; ++i) {
    if (frame_sizes_[i] == 0 || frame_sizes_[i] > max_allowed_compressed) {
      ALOGE("EarlyBootAnimation: Invalid compressed frame size %u at index %u",
            frame_sizes_[i], i);
      frame_sizes_.clear();
      frame_offsets_.clear();
      return false;
    }
    if (std::numeric_limits<uint64_t>::max() - current_offset <
        frame_sizes_[i]) {
      ALOGE("EarlyBootAnimation: Frame offset overflow at index %u", i);
      frame_sizes_.clear();
      frame_offsets_.clear();
      return false;
    }
    frame_offsets_[i] = current_offset;
    current_offset += frame_sizes_[i];
  }

  struct stat st{};
  if (fstat(fd, &st) == -1) {
    ALOGE("EarlyBootAnimation: Failed to stat animation file");
    frame_sizes_.clear();
    frame_offsets_.clear();
    return false;
  }

  if (current_offset > static_cast<uint64_t>(st.st_size)) {
    ALOGE(
        "EarlyBootAnimation: Total frame data size %llu exceeds file size %lld",
        static_cast<unsigned long long>(current_offset),
        static_cast<long long>(st.st_size));
    frame_sizes_.clear();
    frame_offsets_.clear();
    return false;
  }

  return true;
}

void EarlyBootAnimation::SetAnimationState(AnimationState state) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (state_ == state) {
    return;
  }
  state_ = state;
  cv_.notify_all();
}

void EarlyBootAnimation::WaitForCompletion() {
  if (state_ != AnimationState::kRunning) {
    return;
  }
  ATRACE_CALL();
  std::unique_lock<std::mutex> lock(mutex_);
  // Short-circuit if already completed or stopped.
  if (state_ != AnimationState::kRunning) {
    return;
  }

  // Calculate the total expected animation runtime dynamically: total frame
  // playback duration (num_frames * frame_duration_) plus the first-frame hold
  // duration plus the programmable post-frame hold duration (hold_duration_ms),
  // with an added 3-second safety watchdog buffer to prevent false timeouts.
  const auto expected_duration = (header_.num_frames * frame_duration_) +
                                 std::chrono::milliseconds(
                                     first_frame_hold_ms_) +
                                 std::chrono::milliseconds(
                                     header_.hold_duration_ms);
  static constexpr auto kWatchdogBuffer = std::chrono::seconds(5);
  const auto max_wait_duration = expected_duration + kWatchdogBuffer;

  ALOGD(
      "EarlyBootAnimation: Waiting for animation to complete (timeout: %" PRId64
      " ms)",
      static_cast<int64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              max_wait_duration)
              .count()));

  const auto wait_deadline = std::chrono::steady_clock::now() +
                             max_wait_duration;
  if (!cv_.wait_until(lock, wait_deadline, [this] {
        return state_ == AnimationState::kCompleted ||
               state_ == AnimationState::kStopped;
      })) {
    ALOGW(
        "EarlyBootAnimation: Timed out waiting for animation to complete after "
        "%" PRId64 " ms",
        static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                max_wait_duration)
                .count()));
  }
}

void EarlyBootAnimation::Stop() {
  // Ensure teardown runs exactly once across concurrent callers (e.g.
  // boot_thread_ and SurfaceFlinger) without holding mutex_ while joining.
  std::call_once(stop_flag_, [this]() {
    ATRACE_NAME("EarlyBootAnimation::Stop");
    SetAnimationState(AnimationState::kStopped);

    ALOGD("EarlyBootAnimation: Stopping animation");
    if (thread_.joinable()) {
      ALOGD("EarlyBootAnimation: Joining thread");
      thread_.join();
    }

    fd_.reset();
    const bool
        locked = WithLockedDisplay(display_, hwc_, [this](HwcDisplay& display) {
          // Wait for any in-flight non-blocking pageflip to latch at vblank
          // before destroying the dumb buffers and DRM framebuffers in
          // FreeBuffers().
          WaitForLastFrame();
          FreeBuffers(/*defer_front_buffer=*/true);
          if (display.GetBootAnimationState() ==
              HwcDisplay::BootAnimationState::kActive) {
            display.SetBootAnimationState(
                HwcDisplay::BootAnimationState::kCleanup);
          }
          return true;
        });
    if (!locked) {
      FreeBuffers(/*defer_front_buffer=*/false, /*display_accessible=*/false);
    }
    Properties::SetEarlyBootAnimationCompleted(true);
    ALOGD("EarlyBootAnimation: Stopped");
  });
}

void EarlyBootAnimation::Loop(UniqueFd fd) {
  ATRACE_CALL();

  if (!fd) {
    ALOGE("EarlyBootAnimation: Invalid animation file descriptor in loop");
    SetAnimationState(AnimationState::kCompleted);
    return;
  }

  if (lseek(*fd, static_cast<off_t>(frame_data_offset_), SEEK_SET) ==
      static_cast<off_t>(-1)) {
    ALOGE("EarlyBootAnimation: Failed to seek to frame data offset %llu",
          static_cast<unsigned long long>(frame_data_offset_));
    SetAnimationState(AnimationState::kCompleted);
    return;
  }
  uint32_t drm_format = header_.format;
  static constexpr uint32_t kBitsPerByte = 8U;
  uint32_t bytes_per_pixel = BufferInfoGetter::DrmFormatToBpp(drm_format) /
                             kBitsPerByte;

  // Pre-allocate buffers
  const uint32_t
      max_compressed_size = (compressed_ && !frame_sizes_.empty())
                                ? *std::max_element(frame_sizes_.begin(),
                                                    frame_sizes_.end())
                                : 0U;
  std::vector<uint8_t> compressed_buf(max_compressed_size);

  size_t frame_size = static_cast<size_t>(header_.width) * header_.height *
                      bytes_per_pixel;
  std::vector<uint8_t> frame_buf(frame_size);

  int back_idx = 0;
  uint32_t frame_count = 0;
  uint32_t hold_count = 0;

  while (state_ == AnimationState::kRunning) {
    ATRACE_NAME("HwcBootAnimFrame");
    ATRACE_INT("HwcBootAnimFrameIdx", frame_count);
    auto frame_deadline = std::chrono::steady_clock::now() + frame_duration_;

    if (frame_count >= header_.num_frames) {
      ALOGD("EarlyBootAnimation: Reached end of frames, stopping animation");
      break;
    }

    const bool wait_for_recycle = frame_count >= buffers_.size();
    if (compressed_) {
      if (!ReadCompressedFrame(*fd, frame_count, compressed_buf) ||
          !DecompressAndWriteFrame(compressed_buf, frame_sizes_[frame_count],
                                   back_idx, bytes_per_pixel, frame_buf,
                                   wait_for_recycle)) {
        ALOGE("EarlyBootAnimation: Failed reading compressed frame %u",
              frame_count);
        break;
      }
    } else {
      if (!ReadFrame(*fd, frame_size, frame_buf) ||
          !WriteFrameToDmaBuf(frame_buf, back_idx, bytes_per_pixel,
                              wait_for_recycle)) {
        ALOGE("EarlyBootAnimation: Failed to write raw frame %u to dma buffer",
              frame_count);
        break;
      }
    }

    const bool presented = PresentFrame(back_idx, frame_count);
    if (!presented) {
      if (frame_count == 0) {
        ALOGE(
            "EarlyBootAnimation: Failed to present frame %u, stopping "
            "animation",
            frame_count);
        break;
      }
      ALOGW("EarlyBootAnimation: Failed to present frame %u, dropping frame",
            frame_count);
    }

    if (frame_count == 0 && first_frame_hold_ms_ > 0) {
      const auto first_frame_hold = std::chrono::milliseconds(
          first_frame_hold_ms_);
      ALOGD("EarlyBootAnimation: First frame committed, holding for %lldms",
            static_cast<long long>(first_frame_hold.count()));
      {
        std::unique_lock<std::mutex> lock(mutex_);
        if (cv_.wait_for(lock, first_frame_hold, [this] {
              return state_ != AnimationState::kRunning;
            })) {
          ALOGD(
              "EarlyBootAnimation: Cancelled first-frame hold due to inactive "
              "animation");
          break;
        }
      }
      frame_deadline += first_frame_hold;
    }

    // Programmable frame hold logic: hold the target frame once committed to
    // display
    if (frame_count == header_.hold_frame && hold_count == 0) {
      HandleFrameHold();
      hold_count = 1;
      frame_deadline += std::chrono::milliseconds(header_.hold_duration_ms);
    }

    if (presented) {
      back_idx = 1 - back_idx;
    }
    frame_count++;

    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait_until(lock, frame_deadline,
                     [this] { return state_ != AnimationState::kRunning; });
    }
  }

  // Wait for the final non-blocking pageflip to latch at vblank before
  // signaling kCompleted so WaitForCompletion() callers observe a settled CRTC.
  if (frame_count > 0) {
    WaitForLastFrame();
  }

  if (state_ == AnimationState::kRunning) {
    SetAnimationState(AnimationState::kCompleted);
  }

  ALOGD("EarlyBootAnimation: Loop finished. Processed %u frames", frame_count);
}

bool EarlyBootAnimation::ReadHeader(int fd) {
  if (lseek(fd, 0, SEEK_SET) == static_cast<off_t>(-1)) {
    ALOGE("EarlyBootAnimation: Failed to seek to start of header");
    return false;
  }
  if (read(fd, &header_, sizeof(header_)) != sizeof(header_)) {
    ALOGE("EarlyBootAnimation: Failed to read header");
    return false;
  }
  if (memcmp(header_.magic.data(), "RAWF", 4) == 0) {
    compressed_ = false;
  } else if (memcmp(header_.magic.data(), "LZ4F", 4) == 0) {
#if HAS_LZ4
    compressed_ = true;
#else
    ALOGE(
        "EarlyBootAnimation: LZ4 compressed animation not supported (built "
        "without HAS_LZ4)");
    return false;
#endif
  } else {
    ALOGE(
        "EarlyBootAnimation: Invalid magic 0x%02x%02x%02x%02x (expected RAWF "
        "or LZ4F)",
        static_cast<uint8_t>(header_.magic[0]),
        static_cast<uint8_t>(header_.magic[1]),
        static_cast<uint8_t>(header_.magic[2]),
        static_cast<uint8_t>(header_.magic[3]));
    return false;
  }

  if (header_.width == 0 || header_.height == 0) {
    ALOGE("EarlyBootAnimation: Invalid dimensions %ux%u", header_.width,
          header_.height);
    return false;
  }
  if (header_.fps == 0 || header_.fps > kMaxFps) {
    ALOGE("EarlyBootAnimation: Invalid FPS %u", header_.fps);
    return false;
  }
  if (header_.num_frames == 0 || header_.num_frames > kMaxFrames) {
    ALOGE("EarlyBootAnimation: Invalid frame count %u", header_.num_frames);
    return false;
  }

  if (header_.hold_duration_ms > kMaxHoldDurationMs) {
    ALOGE("EarlyBootAnimation: Hold duration %u ms exceeds %u ms",
          header_.hold_duration_ms, kMaxHoldDurationMs);
    return false;
  }
  if (header_.hold_frame >= header_.num_frames &&
      header_.hold_duration_ms > 0) {
    ALOGW("EarlyBootAnimation: hold_frame %u >= num_frames %u",
          header_.hold_frame, header_.num_frames);
    return false;
  }

  frame_data_offset_ = sizeof(AnimationHeader);
  return true;
}

void EarlyBootAnimation::HandleFrameHold() {
  ALOGD("EarlyBootAnimation: Reached frame %u, starting %ums hold",
        header_.hold_frame, header_.hold_duration_ms);
  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (cv_.wait_for(lock, std::chrono::milliseconds(header_.hold_duration_ms),
                     [this] { return state_ != AnimationState::kRunning; })) {
      ALOGD("EarlyBootAnimation: Cancelled hold due to inactive animation");
      return;
    }
  }
  ALOGD("EarlyBootAnimation: Completed frame hold");
}

bool EarlyBootAnimation::ReadFrame(int fd, size_t frame_size,
                                   std::vector<uint8_t>& out_frame_buf) {
  // NOLINTNEXTLINE(clang-analyzer-unix.BlockInCriticalSection)
  ssize_t bytes_read = read(fd, out_frame_buf.data(), frame_size);
  if (bytes_read != static_cast<ssize_t>(frame_size)) {
    ALOGD("EarlyBootAnimation: Reached end of file");
    return false;
  }
  return true;
}

bool EarlyBootAnimation::ReadCompressedFrame(
    int fd, uint32_t frame_idx,
    std::vector<uint8_t>& out_compressed_buf) const {
  if (frame_idx >= header_.num_frames || frame_idx >= frame_offsets_.size()) {
    ALOGE("Invalid frame ID: %u", frame_idx);
    return false;
  }

  uint64_t offset = frame_offsets_[frame_idx];
  if (lseek(fd, static_cast<off_t>(offset), SEEK_SET) ==
      static_cast<off_t>(-1)) {
    ALOGE("EarlyBootAnimation: Failed to seek to frame %u (offset=%llu)",
          frame_idx, static_cast<unsigned long long>(offset));
    return false;
  }

  uint32_t compressed_size = frame_sizes_[frame_idx];
  if (compressed_size > out_compressed_buf.size()) {
    ALOGE("EarlyBootAnimation: Compressed size %u exceeds buffer size %zu",
          compressed_size, out_compressed_buf.size());
    return false;
  }
  // NOLINTNEXTLINE(clang-analyzer-unix.BlockInCriticalSection)
  if (read(fd, out_compressed_buf.data(), compressed_size) !=
      static_cast<ssize_t>(compressed_size)) {
    ALOGE("EarlyBootAnimation: Failed to read compressed frame %u", frame_idx);
    return false;
  }

  return true;
}

#if HAS_LZ4
bool EarlyBootAnimation::DecompressAndWriteFrame(
    const std::vector<uint8_t>& compressed_buf, uint32_t compressed_size,
    int back_idx, uint32_t bytes_per_pixel,
    std::vector<uint8_t>& out_decompressed_buf, bool wait_for_recycle) {
  const int decompressed_bytes = LZ4_decompress_safe(
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      reinterpret_cast<const char*>(compressed_buf.data()),
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      reinterpret_cast<char*>(out_decompressed_buf.data()),
      static_cast<int>(compressed_size),
      static_cast<int>(out_decompressed_buf.size()));

  if (decompressed_bytes < 0 ||
      static_cast<size_t>(decompressed_bytes) != out_decompressed_buf.size()) {
    ALOGE(
        "EarlyBootAnimation: LZ4 decompression failed (result=%d, "
        "expected=%zu)",
        decompressed_bytes, out_decompressed_buf.size());
    return false;
  }

  if (!WriteFrameToDmaBuf(out_decompressed_buf, back_idx, bytes_per_pixel,
                          wait_for_recycle)) {
    ALOGE(
        "EarlyBootAnimation: Failed to write decompressed frame to DMA buffer");
    return false;
  }

  return true;
}
#else
// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
bool EarlyBootAnimation::DecompressAndWriteFrame(
    const std::vector<uint8_t>& /*compressed_buf*/,
    uint32_t /*compressed_size*/, int /*back_idx*/,
    uint32_t /*bytes_per_pixel*/,
    std::vector<uint8_t>& /*out_decompressed_buf*/, bool /*wait_for_recycle*/) {
  ALOGE("EarlyBootAnimation: LZ4 support disabled at build time");
  return false;
}
#endif

bool EarlyBootAnimation::WriteFrameToDmaBuf(
    const std::vector<uint8_t>& frame_buf, int back_idx,
    uint32_t bytes_per_pixel, bool wait_for_recycle) {
  if (back_idx < 0 || static_cast<size_t>(back_idx) >= buffers_.size()) {
    ALOGE("EarlyBootAnimation: Invalid back buffer index %d", back_idx);
    return false;
  }

  uint8_t* dst = nullptr;
  std::optional<ScopedGraphicBufferLock> buffer_lock;
  if (buffers_[back_idx].gralloc_handle == nullptr) {
    dst = static_cast<uint8_t*>(buffers_[back_idx].mmap_addr);
  } else {
    int fence_fd = -1;
    if (wait_for_recycle) {
      if (buffers_[back_idx].release_fence) {
        fence_fd = DupFd(buffers_[back_idx].release_fence);
        buffers_[back_idx].release_fence.reset();
      } else {
        WaitForLastFrame();
      }
    }
    buffer_lock.emplace(buffers_[back_idx].gralloc_handle,
                        buffers_[back_idx].bi.width,
                        buffers_[back_idx].bi.height, fence_fd);
    if (buffer_lock->Status() != android::OK) {
      ALOGE("EarlyBootAnimation: GraphicBufferMapper lock failed (err=%d)",
            buffer_lock->Status());
      return false;
    }
    dst = static_cast<uint8_t*>(buffer_lock->Vaddr());
  }

  if (dst == nullptr) {
    ALOGE("EarlyBootAnimation: Null destination pointer for buffer %d",
          back_idx);
    return false;
  }

  const size_t row_bytes = static_cast<size_t>(header_.width) * bytes_per_pixel;
  const size_t required_src_bytes = row_bytes * header_.height;
  if (frame_buf.size() < required_src_bytes) {
    ALOGE("EarlyBootAnimation: Source frame buffer too small (%zu < %zu)",
          frame_buf.size(), required_src_bytes);
    return false;
  }

  const size_t required_dst_size = static_cast<size_t>(offset_y_ +
                                                       header_.height) *
                                   buffers_[back_idx].pitch;
  if (buffers_[back_idx].mmap_size < required_dst_size) {
    ALOGE("EarlyBootAnimation: Destination buffer size too small (%zu < %zu)",
          buffers_[back_idx].mmap_size, required_dst_size);
    return false;
  }

  if ((static_cast<size_t>(offset_x_) * bytes_per_pixel) + row_bytes >
      buffers_[back_idx].pitch) {
    ALOGE("EarlyBootAnimation: Horizontal frame bounds exceed pitch (%zu > %u)",
          (static_cast<size_t>(offset_x_) * bytes_per_pixel) + row_bytes,
          buffers_[back_idx].pitch);
    return false;
  }

  int prime_fd = buffers_[back_idx].prime_fd;
  struct dma_buf_sync sync_args{};
  int ret = 0;

  if (buffers_[back_idx].gralloc_handle == nullptr) {
    if (prime_fd < 0) {
      ALOGE("EarlyBootAnimation: Invalid prime_fd");
      return false;
    }

    // Only wait before CPU writes when recycling a buffer that was previously
    // scanned out (frames >= buffers_.size()); idle initial buffers can be
    // populated while the prior frame's non-blocking flip is still in flight.
    if (wait_for_recycle) {
      if (buffers_[back_idx].release_fence) {
        WaitForFence(buffers_[back_idx].release_fence, "write recycle fence");
        buffers_[back_idx].release_fence.reset();
      } else {
        WaitForLastFrame();
      }
    }

    // DMA_BUF_IOCTL_SYNC ensures CPU cache lines are flushed to device-visible
    // memory for cached DMA buffers.
    sync_args.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE;
    // DMA_BUF_IOCTL_SYNC can be interrupted by signals (EINTR) or fail with
    // EAGAIN if fences are temporarily busy, so retry until completion or a
    // hard error.
    do {
      // NOLINTNEXTLINE(misc-include-cleaner)
      ret = ioctl(prime_fd, DMA_BUF_IOCTL_SYNC, &sync_args);
    } while (ret < 0 && (errno == EINTR || errno == EAGAIN));
    if (ret < 0) {
      if (errno == ENOTTY) {
        ALOGW("EarlyBootAnimation: DMA-BUF sync ioctl not supported by driver");
      } else {
        ALOGE("EarlyBootAnimation: DMA_BUF_SYNC_START failed (errno=%d)",
              errno);
        return false;
      }
    }
  }

  // Apply offset to center the animation in the pre-filled opaque-black buffer.
  const size_t anim_offset = (static_cast<size_t>(offset_y_) *
                              buffers_[back_idx].pitch) +
                             (static_cast<size_t>(offset_x_) * bytes_per_pixel);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
  uint8_t* anim_dst = dst + anim_offset;

  const uint8_t* src = frame_buf.data();
  const uint32_t pitch = buffers_[back_idx].pitch;

  for (uint32_t y = 0; y < header_.height; ++y) {
    std::memcpy(anim_dst, src, row_bytes);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    anim_dst += pitch;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    src += row_bytes;
  }

  if (buffers_[back_idx].gralloc_handle == nullptr) {
    sync_args.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
    // Retry on EINTR or EAGAIN until the sync completes or encounters a hard
    // error.
    do {
      // NOLINTNEXTLINE(misc-include-cleaner)
      ret = ioctl(prime_fd, DMA_BUF_IOCTL_SYNC, &sync_args);
    } while (ret < 0 && (errno == EINTR || errno == EAGAIN));
    if (ret < 0) {
      if (errno == ENOTTY) {
        ALOGW("EarlyBootAnimation: DMA-BUF sync ioctl not supported by driver");
      } else {
        ALOGE("EarlyBootAnimation: DMA_BUF_SYNC_END failed (errno=%d)", errno);
        return false;
      }
    }
  }

  return true;
}

bool EarlyBootAnimation::PresentFrame(int back_idx, uint32_t frame_count) {
  if (state_ != AnimationState::kRunning || display_ == nullptr) {
    ALOGE(
        "EarlyBootAnimation: Attempting to present frames for a stopped "
        "animation or null display");
    return false;
  }

  return WithLockedDisplay(
      display_, hwc_,
      [this, back_idx, frame_count](HwcDisplay& display) -> bool {
        if (display.IsInHeadlessMode()) {
          ALOGE(
              "EarlyBootAnimation: Attempting to present frames on headless "
              "display");
          return false;
        }

        const HwcDisplayConfig* current_config = display.GetCurrentConfig();
        if (current_config == nullptr) {
          ALOGE("EarlyBootAnimation: No active display config for frame %u",
                frame_count);
          return false;
        }

        // For Gralloc-allocated buffers (Qualcomm SDM), delegate to the staged
        // composition path.
        if (buffers_[back_idx].gralloc_handle != nullptr) {
          return ValidateAndPresentFrame(back_idx, frame_count);
        }

        // Non-gralloc path: direct KMS Atomic Commit for DRM dumb buffers.
        AtomicCommitArgs
            commit_args = display.CreateModesetCommit(current_config,
                                                      buffers_[back_idx]
                                                          .hwc_layer
                                                          ->GetLayerData());
        // CreateModesetCommit() populates both display_mode and
        // power_mode = kOn for initial modesets. Clear both so per-frame
        // animation updates execute as pure seamless plane pageflips rather
        // than power-mode transitions.
        commit_args.display_mode.reset();
        commit_args.power_mode.reset();
        commit_args.seamless = true;
        commit_args.blocking = false;

        if (!commit_args.composition) {
          ALOGE(
              "EarlyBootAnimation: Failed to create composition plan for "
              "frame %u",
              frame_count);
          return false;
        }

        // Initial secondary buffers skipped waiting before memcpy so CPU
        // preparation could overlap with scanout; wait here before submitting
        // the next DRM_MODE_ATOMIC_NONBLOCK commit to avoid -EBUSY on the
        // active CRTC.
        if (frame_count > 0 && frame_count < buffers_.size()) {
          WaitForLastFrame();
        }

        auto result = display.ExecuteAtomicCommit(commit_args);
        if (!result.IsSuccess()) {
          ALOGE("EarlyBootAnimation: Failed to commit frame %u, error_code=%d",
                frame_count, result.GetStatus().error_code);
          return false;
        }
        return true;
      });
}

void EarlyBootAnimation::WaitForLastFrame() const {
  if (display_ != nullptr && !display_->IsInHeadlessMode() &&
      display_->GetPipe().atomic_state_manager != nullptr) {
    display_->GetPipe().atomic_state_manager->WaitLastFrame();
  }
}

bool EarlyBootAnimation::ValidateAndPresentFrame(int back_idx,
                                                 uint32_t frame_count) {
  if (display_ == nullptr || buffers_[back_idx].hwc_layer == nullptr) {
    ALOGE("EarlyBootAnimation: Missing display or buffer for frame %u",
          frame_count);
    return false;
  }

  const auto& layer_data = buffers_[back_idx].hwc_layer->GetLayerData();
  if (!layer_data.bi.has_value()) {
    ALOGE("EarlyBootAnimation: Missing BufferInfo for frame %u", frame_count);
    return false;
  }

  HwcLayer* anim_layer = display_->get_layer(kEarlyAnimLayerId);
  if (anim_layer == nullptr) {
    ALOGE("EarlyBootAnimation: Missing anim_layer for frame %u", frame_count);
    return false;
  }

  anim_layer->SetLayerProperties({
      .buffer =
          HwcLayer::Buffer{
              .bi = *layer_data.bi,
              .fb = layer_data.fb,
              .fence = {},
          },
      .composition_type = CompositionType::kDevice,
  });

  display_->ValidateStagedComposition();
  if (anim_layer->GetValidatedType() != CompositionType::kDevice) {
    ALOGW(
        "EarlyBootAnimation: Frame %u did not validate for device composition "
        "(type=%d); skipping present",
        frame_count, static_cast<int>(anim_layer->GetValidatedType()));
    return false;
  }
  display_->AcceptValidatedComposition();
  SharedFd out_present_fence;
  std::vector<HwcDisplay::ReleaseFence> out_release_fences;
  if (!display_->PresentStagedComposition(std::nullopt, out_present_fence,
                                          out_release_fences)) {
    ALOGW("EarlyBootAnimation: PresentStagedComposition failed for frame %u",
          frame_count);
    return false;
  }
  const auto next_front_idx = static_cast<size_t>(back_idx);
  if (front_buffer_idx_.has_value() && *front_buffer_idx_ != next_front_idx) {
    SharedFd prev_release_fence;
    for (const auto& [layer_id, fence] : out_release_fences) {
      if (layer_id == kEarlyAnimLayerId) {
        prev_release_fence = fence;
        break;
      }
    }
    if (!prev_release_fence) {
      prev_release_fence = out_present_fence;
    }
    buffers_[*front_buffer_idx_].release_fence = std::move(prev_release_fence);
  }
  front_buffer_idx_ = next_front_idx;
  return true;
}

#ifdef __BIONIC__
bool EarlyBootAnimation::AllocateGrallocBuffer(size_t idx,
                                               uint32_t display_width,
                                               uint32_t display_height,
                                               uint32_t drm_format) {
  auto pixel_format = DrmFormatToPixelFormat(drm_format);
  if (!pixel_format.has_value()) {
    ALOGE("EarlyBootAnimation: Unsupported DRM format 0x%08x for gralloc",
          drm_format);
    return false;
  }

  if (!gralloc_buffer_cache_.has_value()) {
    gralloc_buffer_cache_.emplace([this](BufferInfo& b) {
      return display_->GetPipe().importer->GetOrCreateFbId(&b);
    });
  }

  uint32_t stride = 0;
  status_t err = android::GraphicBufferAllocator::get()
                     .allocate(display_width, display_height, *pixel_format, 1,
                               GraphicBuffer::USAGE_HW_COMPOSER |
                                   GraphicBuffer::USAGE_SW_WRITE_OFTEN,
                               &buffers_[idx].gralloc_handle, &stride,
                               "EarlyBootAnimation");
  if (err != android::OK || buffers_[idx].gralloc_handle == nullptr) {
    ALOGE("EarlyBootAnimation: Failed to allocate gralloc buffer %zu (err=%d)",
          idx, err);
    return false;
  }

  auto hwc_buf = gralloc_buffer_cache_
                     ->HandleNextBuffer(buffers_[idx].gralloc_handle,
                                        SharedFd(), static_cast<int32_t>(idx));
  if (!hwc_buf.has_value()) {
    ALOGE("EarlyBootAnimation: HandleNextBuffer failed for gralloc buffer %zu",
          idx);
    return false;
  }

  buffers_[idx].bi = hwc_buf->bi;
  buffers_[idx].fb_id_handle = hwc_buf->fb;
  buffers_[idx].pitch = buffers_[idx].bi.pitches[0];
  buffers_[idx].prime_fd = buffers_[idx].bi.prime_fds[0];
  const size_t plane_size = static_cast<size_t>(buffers_[idx].pitch) *
                            display_height;
  buffers_[idx].mmap_size = plane_size;

  ScopedGraphicBufferLock buffer_lock(buffers_[idx].gralloc_handle,
                                      display_width, display_height);
  if (buffer_lock.Status() != android::OK || buffer_lock.Vaddr() == nullptr) {
    ALOGE(
        "EarlyBootAnimation: GraphicBufferMapper lock failed for gralloc "
        "buffer %zu (err=%d)",
        idx, buffer_lock.Status());
    return false;
  }

  FillOpaqueBlackMargins(buffer_lock.Vaddr(), plane_size, idx, display_width,
                         display_height, buffers_[idx].bi.format);
  return true;
}
#else
// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
bool EarlyBootAnimation::AllocateGrallocBuffer(size_t /*idx*/,
                                               uint32_t /*display_width*/,
                                               uint32_t /*display_height*/,
                                               uint32_t /*drm_format*/) {
  ALOGE("EarlyBootAnimation: Gralloc allocation is not supported on host");
  return false;
}
#endif

bool EarlyBootAnimation::AllocateDumbBuffer(size_t idx, uint32_t display_width,
                                            uint32_t display_height,
                                            uint32_t drm_format) {
  auto bi_opt = display_->GetPipe()
                    .device
                    ->CreateDumbBuffer(display_width, display_height,
                                       drm_format,
                                       // NOLINTNEXTLINE(misc-include-cleaner)
                                       DRM_CLOEXEC | DRM_RDWR);
  if (!bi_opt) {
    ALOGE("EarlyBootAnimation: Failed to allocate dumb buffer %zu", idx);
    return false;
  }

  buffers_[idx].bi = bi_opt.value();
  ALOGD(
      "HWC_DUMB_BUFFER: Allocated dumb buffer %zu (width=%u, height=%u, "
      "format=%u, pitch=%u, size=%u)",
      idx, buffers_[idx].bi.width, buffers_[idx].bi.height,
      buffers_[idx].bi.format, buffers_[idx].bi.pitches[0],
      buffers_[idx].bi.sizes[0]);

  if (buffers_[idx].bi.prime_fds[0] < 0 || buffers_[idx].bi.sizes[0] == 0) {
    ALOGE("EarlyBootAnimation: Invalid fd or size for dumb buffer %zu", idx);
    return false;
  }

  void* ptr = mmap(nullptr, buffers_[idx].bi.sizes[0],
                   // NOLINTNEXTLINE(misc-include-cleaner)
                   PROT_READ | PROT_WRITE, MAP_SHARED,
                   buffers_[idx].bi.prime_fds[0], 0);
  if (ptr == MAP_FAILED) {
    ALOGE("EarlyBootAnimation: Failed to mmap dumb buffer %zu (errno=%d)", idx,
          errno);
    return false;
  }

  buffers_[idx].mmap_addr = ptr;
  buffers_[idx].mmap_size = buffers_[idx].bi.sizes[0];
  buffers_[idx].pitch = buffers_[idx].bi.pitches[0];
  buffers_[idx].prime_fd = buffers_[idx].bi.prime_fds[0];
  FillOpaqueBlackMargins(ptr, buffers_[idx].bi.sizes[0], idx, display_width,
                         display_height, buffers_[idx].bi.format);

  auto fb = display_->GetPipe().importer->GetOrCreateFbId(&buffers_[idx].bi);
  if (!fb) {
    ALOGE("EarlyBootAnimation: Failed to get FB for dumb buffer %zu", idx);
    return false;
  }
  buffers_[idx].fb_id_handle = fb;
  return true;
}

void EarlyBootAnimation::FillOpaqueBlackMargins(void* dst, size_t buffer_size,
                                                size_t idx,
                                                uint32_t display_width,
                                                uint32_t display_height,
                                                uint32_t drm_format) const {
  if (dst == nullptr || buffer_size == 0 || idx >= buffers_.size() ||
      display_width == 0 || display_height == 0) {
    return;
  }

  const size_t pitch_bytes = buffers_[idx].pitch;
  if (pitch_bytes == 0) {
    return;
  }

  static constexpr uint32_t kBitsPerByte = 8U;
  const size_t bytes_per_pixel = BufferInfoGetter::DrmFormatToBpp(drm_format) /
                                 kBitsPerByte;
  if (bytes_per_pixel == 0) {
    return;
  }

  const uint32_t off_x = std::min(offset_x_, display_width);
  const uint32_t off_y = std::min(offset_y_, display_height);
  const uint32_t anim_w = std::min(header_.width, display_width - off_x);
  const uint32_t anim_h = std::min(header_.height, display_height - off_y);
  if (anim_w == 0 || anim_h == 0) {
    FillOpaqueBlack(dst, buffer_size, drm_format);
    return;
  }

  auto* base = static_cast<uint8_t*>(dst);
  auto fill_span = [&](size_t byte_offset, size_t byte_count) {
    if (byte_count == 0 || byte_offset >= buffer_size) {
      return;
    }
    const size_t clamped_len = std::min(byte_count, buffer_size - byte_offset);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    FillOpaqueBlack(base + byte_offset, clamped_len, drm_format);
  };

  if (off_y > 0) {
    fill_span(0, static_cast<size_t>(off_y) * pitch_bytes);
  }

  const size_t row_limit_bytes = std::min(pitch_bytes,
                                          static_cast<size_t>(display_width) *
                                              bytes_per_pixel);
  const size_t left_bytes = std::min(static_cast<size_t>(off_x) *
                                         bytes_per_pixel,
                                     row_limit_bytes);
  const uint32_t right_x = off_x + anim_w;
  const size_t right_start_in_row = static_cast<size_t>(right_x) *
                                    bytes_per_pixel;
  const size_t right_bytes = (right_x < display_width &&
                              right_start_in_row < row_limit_bytes)
                                 ? (row_limit_bytes - right_start_in_row)
                                 : 0U;

  const uint32_t bottom_y = off_y + anim_h;
  if (left_bytes > 0 || right_bytes > 0) {
    for (uint32_t y = off_y; y < bottom_y; ++y) {
      const size_t row_offset = static_cast<size_t>(y) * pitch_bytes;
      if (row_offset >= buffer_size) {
        break;
      }
      fill_span(row_offset, left_bytes);
      fill_span(row_offset + right_start_in_row, right_bytes);
    }
  }

  if (bottom_y < display_height) {
    const uint32_t bottom_rows = display_height - bottom_y;
    fill_span(static_cast<size_t>(bottom_y) * pitch_bytes,
              static_cast<size_t>(bottom_rows) * pitch_bytes);
  }
}

bool EarlyBootAnimation::AllocateBuffers(
    uint32_t format, const HwcDisplayConfig* current_config) {
  uint32_t drm_format = format;
  if (drm_format == 0) {
    ALOGE("EarlyBootAnimation: Unsupported format %u", format);
    return false;
  }

  uint32_t display_width = current_config->mode.GetRawMode().hdisplay;
  uint32_t display_height = current_config->mode.GetRawMode().vdisplay;

  if (header_.width > display_width || header_.height > display_height) {
    ALOGE("EarlyBootAnimation: Animation size %ux%u exceeds display size %ux%u",
          header_.width, header_.height, display_width, display_height);
    return false;
  }

  offset_x_ = (display_width - header_.width) / 2;
  offset_y_ = (display_height - header_.height) / 2;

  ALOGD(
      "EarlyBootAnimation: Centering %ux%u animation on %ux%u display at "
      "(%u,%u)",
      header_.width, header_.height, display_width, display_height, offset_x_,
      offset_y_);

  DstRectInfo display_frame{
      .i_rect = IRect{.left = 0,
                      .top = 0,
                      .right = static_cast<int32_t>(display_width),
                      .bottom = static_cast<int32_t>(display_height)}};

  SrcRectInfo source_crop{
      .f_rect = FRect{.left = 0.0F,
                      .top = 0.0F,
                      .right = static_cast<float>(display_width),
                      .bottom = static_cast<float>(display_height)}};

  const bool use_gralloc = Properties::EarlyBootUseGralloc();

  for (size_t i = 0; i < buffers_.size(); ++i) {
    const bool allocated = use_gralloc
                               ? AllocateGrallocBuffer(i, display_width,
                                                       display_height,
                                                       drm_format)
                               : AllocateDumbBuffer(i, display_width,
                                                    display_height, drm_format);
    if (!allocated) {
      FreeBuffers();
      return false;
    }

    // HDR is not supported by early boot animation; treat all pixel formats
    // (including 10-bpc formats used to avoid 8-bpc gradient banding) as SDR.
    buffers_[i].hwc_layer = std::make_unique<HwcLayer>(display_);
    buffers_[i].hwc_layer->SetLayerProperties({
        .buffer = std::optional<HwcLayer::Buffer>({
            .bi = buffers_[i].bi,
            .fb = buffers_[i].fb_id_handle,
            .fence = {},
        }),
        .blend_mode = BufferBlendMode::kNone,
        .sample_range = BufferSampleRange::kFullRange,
        .colorspace = HwcColorspace::kBt709,
        .transfer_func = TransferFunction::kSrgb,
        .composition_type = CompositionType::kDevice,
        .display_frame = display_frame,
        .alpha = kAlphaOpaque,
        .source_crop = source_crop,
        .z_order = 0,
    });
  }

  if (use_gralloc) {
    if (!display_->CreateLayer(kEarlyAnimLayerId)) {
      ALOGE("EarlyBootAnimation: Failed to create early animation layer");
      FreeBuffers();
      return false;
    }
    anim_layer_created_ = true;
    HwcLayer* anim_layer = display_->get_layer(kEarlyAnimLayerId);
    if (anim_layer == nullptr) {
      ALOGE("EarlyBootAnimation: Missing early animation layer after creation");
      FreeBuffers();
      return false;
    }
    anim_layer->SetLayerProperties({
        .blend_mode = BufferBlendMode::kNone,
        .sample_range = BufferSampleRange::kFullRange,
        .colorspace = HwcColorspace::kBt709,
        .transfer_func = TransferFunction::kSrgb,
        .composition_type = CompositionType::kDevice,
        .display_frame = display_frame,
        .alpha = kAlphaOpaque,
        .source_crop = source_crop,
        .z_order = 0,
    });
  }
  return true;
}

ConfigId EarlyBootAnimation::SelectBestConfig(
    const HwcDisplayConfig* current,
    const std::vector<HwcDisplayConfig>& configs, float anim_fps) {
  if (current == nullptr) {
    return 0;
  }

  std::optional<ConfigId> best_config_id;
  float current_refresh = current->mode.GetVRefresh();
  float max_refresh = 0.F;

  ALOGD(
      "EarlyBootAnimation: SelectBestConfig for anim_fps=%.2f. Current "
      "config=%u, group_id=%u, refresh=%.2f Hz, output_type=%d",
      anim_fps, current->id, current->group_id, current_refresh,
      static_cast<int>(current->output_type));

  // Pass 1: Search for highest refresh rate config strictly within the same
  // group.
  if (current->group_id != 0) {
    for (const auto& config : configs) {
      if (config.group_id == current->group_id &&
          config.output_type == current->output_type) {
        float refresh = config.mode.GetVRefresh();
        if (refresh > max_refresh) {
          max_refresh = refresh;
          best_config_id = config.id;
        }
      }
    }
  }

  // Pass 2: Fallback to same size and output_type across all configs.
  if (!best_config_id) {
    for (const auto& config : configs) {
      if (config.mode.SameSize(current->mode) &&
          config.output_type == current->output_type) {
        float refresh = config.mode.GetVRefresh();
        if (refresh > max_refresh) {
          max_refresh = refresh;
          best_config_id = config.id;
        }
      }
    }
  }

  if (best_config_id) {
    ALOGD(
        "EarlyBootAnimation: SelectBestConfig selected highest refresh rate "
        "config %u "
        "(%.2f Hz)",
        *best_config_id, max_refresh);
    return *best_config_id;
  }

  // Fallback to current if no matching config found
  ALOGW(
      "EarlyBootAnimation: SelectBestConfig could not find a suitable "
      "config. Falling back to current %u",
      current->id);
  return current->id;
}

void EarlyBootAnimation::FreeBuffers(bool defer_front_buffer,
                                     bool display_accessible) {
  // Caller must hold GetMainLock() and GetMutableDisplay() when display_ is
  // shared across threads.
  if (anim_layer_created_) {
    if (display_accessible && display_ != nullptr) {
      display_->DestroyLayer(kEarlyAnimLayerId);
    }
    anim_layer_created_ = false;
  }
  const std::optional<size_t> active_front_idx = front_buffer_idx_;
  front_buffer_idx_.reset();
  for (size_t i = 0; i < buffers_.size(); ++i) {
    auto& buffer = buffers_[i];
    buffer.hwc_layer.reset();
    if (buffer.mmap_addr != nullptr && buffer.mmap_addr != MAP_FAILED) {
      munmap(buffer.mmap_addr, buffer.mmap_size);
      buffer.mmap_addr = nullptr;
    }
    buffer.mmap_size = 0;
    buffer.pitch = 0;
    buffer.prime_fd = -1;
#ifdef __BIONIC__
    if (display_accessible && defer_front_buffer && active_front_idx == i &&
        buffer.gralloc_handle != nullptr && display_ != nullptr) {
      auto cleanup = std::make_shared<
          DeferredGrallocBufferCleanup>(std::move(buffer.bi),
                                        std::move(buffer.fb_id_handle),
                                        std::exchange(buffer.gralloc_handle,
                                                      nullptr));
      buffer.bi = {};
      buffer.release_fence.reset();
      display_->SetDeferredBootAnimCleanup(std::move(cleanup));
      continue;
    }
#else
    (void)defer_front_buffer;
    (void)active_front_idx;
#endif
    WaitForFence(buffer.release_fence, "free buffer release fence");
    buffer.release_fence.reset();
    buffer.fb_id_handle.reset();
    buffer.bi = {};
#ifdef __BIONIC__
    if (buffer.gralloc_handle != nullptr) {
      android::GraphicBufferAllocator::get().free(buffer.gralloc_handle);
      buffer.gralloc_handle = nullptr;
    }
#endif
  }
  gralloc_buffer_cache_.reset();
}

}  // namespace android::drm_hwcomposer
