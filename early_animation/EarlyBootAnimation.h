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

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <cutils/native_handle.h>

#include "bufferinfo/BufferInfo.h"
#include "bufferinfo/GrallocBufferCache.h"
#include "compositor/LayerData.h"
#include "drm/DrmFbImporter.h"
#include "hwc/HwcDisplayConfigs.h"
#include "hwc/HwcLayer.h"
#include "utils/fd.h"

namespace android::drm_hwcomposer {

class HwcDisplay;
class DrmHwc;

class EarlyBootAnimation {
  friend class EarlyBootAnimationTest;

 public:
  static constexpr ILayerId
      kEarlyAnimLayerId = std::numeric_limits<ILayerId>::max();

  [[nodiscard]] static std::unique_ptr<EarlyBootAnimation> CreateInstance(
      HwcDisplay* display, DrmHwc* hwc = nullptr);
  ~EarlyBootAnimation();

  EarlyBootAnimation(const EarlyBootAnimation&) = delete;
  EarlyBootAnimation& operator=(const EarlyBootAnimation&) = delete;
  EarlyBootAnimation(EarlyBootAnimation&&) = delete;
  EarlyBootAnimation& operator=(EarlyBootAnimation&&) = delete;

  [[nodiscard]] bool Start();
  void Stop();
  void WaitForCompletion();

 private:
  explicit EarlyBootAnimation(HwcDisplay* display, DrmHwc* hwc = nullptr);
  [[nodiscard]] bool Init();
  enum class AnimationState {
    // Animation is completely inactive or terminated. The worker thread has
    // joined and all DRM framebuffers / dumb buffers have been freed or the
    // animation hasn't started yet.
    kStopped,

    // Animation playback is actively running in the background thread,
    // decoding and presenting frames to the display.
    kRunning,

    // Animation playback has finished all frames (or encountered an early
    // exit), but the final frame is still actively scanned out on screen.
    // DRM dumb buffers remain allocated until SurfaceFlinger presents its
    // first frame and invokes Stop(), preventing black screen flicker.
    kCompleted,
  };

  static constexpr size_t kAnimationHeaderSize = 32;

  struct AnimationHeader {
    std::array<char, 4> magic;  // "LZ4F" or similar
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t num_frames;
    uint32_t format;
    uint32_t hold_frame;
    uint32_t hold_duration_ms;
  } __attribute__((packed));
  static_assert(sizeof(AnimationHeader) == kAnimationHeaderSize,
                "AnimationHeader size must be exactly 32 bytes");

  [[nodiscard]] static uint32_t CalculateMultiplier(float vrefresh,
                                                    uint32_t anim_fps);
  [[nodiscard]] static std::chrono::nanoseconds CalculateFrameDuration(
      float vrefresh, uint32_t anim_fps);

  // Queries display configs to select the config with the highest refresh rate
  // matching the current resolution and color format (SDR vs HDR).
  // Maximizing the refresh rate aligns with SurfaceFlinger's default config
  // selection policy upon startup, preventing a disruptive modeset when
  // SurfaceFlinger takes over display control.
  [[nodiscard]] static ConfigId SelectBestConfig(
      const HwcDisplayConfig* current,
      const std::vector<HwcDisplayConfig>& configs, float anim_fps);

  // 240 Hz max refresh rate to prevent division-by-zero and bound frame timing.
  static constexpr uint32_t kMaxFps = 240;
  // 10,000 frames max (~2.7 min @ 60 FPS) to bound index table memory
  // allocation.
  static constexpr uint32_t kMaxFrames = 10000;
  // 10 second max hold duration as a safety watchdog against early boot hangs.
  static constexpr uint32_t kMaxHoldDurationMs = 10000;

  // Main animation worker: drives double-buffered playback, handles frame-rate
  // multiplier pacing, executes the post-animation hold, and transitions state_
  // to kCompleted.
  void Loop(UniqueFd fd);

  // Allocates double-buffered scanout buffers (Gralloc or DRM dumb buffers),
  // pre-fills any letterbox/pillarbox margins with opaque black, initializes
  // scanout HwcLayers, and calculates centering offsets (offset_x_, offset_y_).
  // Returns true on success
  [[nodiscard]] bool AllocateBuffers(uint32_t format,
                                     const HwcDisplayConfig* current_config);
  [[nodiscard]] bool AllocateGrallocBuffer(size_t idx, uint32_t display_width,
                                           uint32_t display_height,
                                           uint32_t drm_format);
  [[nodiscard]] bool AllocateDumbBuffer(size_t idx, uint32_t display_width,
                                        uint32_t display_height,
                                        uint32_t drm_format);
  // Pre-fills only the letterbox/pillarbox margins outside the centered
  // (offset_x_, offset_y_, header_.width, header_.height) region with opaque
  // black, avoiding redundant CPU writes to pixels that frames overwrite.
  void FillOpaqueBlackMargins(void* dst, size_t buffer_size, size_t idx,
                              uint32_t display_width, uint32_t display_height,
                              uint32_t drm_format) const;

  // Unmaps mmap_addr, closes prime_fd, destroys dumb buffers, and resets buffer
  // state. When |defer_front_buffer| is true and an active Gralloc front buffer
  // is currently scanning out on |display_|, its handle/BufferInfo cleanup is
  // handed to |display_| so it stays alive until SurfaceFlinger's replacement
  // frame retires.
  void FreeBuffers(bool defer_front_buffer = false,
                   bool display_accessible = true);

  // Reads and validates the 32-byte header into header_, determines compressed_
  // mode from magic, and initializes frame_data_offset_ to point past the
  // header. Returns true on success
  [[nodiscard]] bool ReadHeader(int fd);

  // Reads per-frame compressed sizes into frame_sizes_, precomputes cumulative
  // seek positions in frame_offsets_ for O(1) frame lookup, and advances
  // frame_data_offset_. Returns true on success
  [[nodiscard]] bool ReadIndexTable(int fd);
  void HandleFrameHold();
  [[nodiscard]] static bool ReadFrame(int fd, size_t frame_size,
                                      std::vector<uint8_t>& out_frame_buf);
  [[nodiscard]] bool ReadCompressedFrame(
      int fd, uint32_t frame_idx,
      std::vector<uint8_t>& out_compressed_buf) const;

  bool WriteFrameToDmaBuf(const std::vector<uint8_t>& frame_buf, int back_idx,
                          uint32_t bytes_per_pixel,
                          bool wait_for_recycle = false);
  [[nodiscard]] bool DecompressAndWriteFrame(
      const std::vector<uint8_t>& compressed_buf, uint32_t compressed_size,
      int back_idx, uint32_t bytes_per_pixel,
      std::vector<uint8_t>& out_decompressed_buf,
      bool wait_for_recycle = false);
  [[nodiscard]] bool PresentFrame(int back_idx, uint32_t frame_count);
  [[nodiscard]] bool ValidateAndPresentFrame(int back_idx,
                                             uint32_t frame_count);
  void WaitForLastFrame() const;
  void SetAnimationState(AnimationState state);

  // Non-owning pointer to the primary internal display. Owned by DrmHwc;
  // guaranteed valid for the animation lifetime because the animation is
  // destroyed prior to display deinit.
  HwcDisplay* const display_;

  // Non-owning pointer to DrmHwc for synchronizing HwcDisplay operations via
  // GetMainLock() followed by GetMutableDisplay(). May be null in standalone
  // unit tests.
  DrmHwc* const hwc_;

  std::thread thread_;
  std::atomic<AnimationState> state_{AnimationState::kStopped};
  std::mutex mutex_;
  std::condition_variable cv_;
  std::once_flag stop_flag_;

  struct BootAnimBuffer {
    BufferInfo bi;
    std::shared_ptr<IDrmFbIdHandle> fb_id_handle;
    SharedFd release_fence;
    void* mmap_addr = nullptr;
    size_t mmap_size = 0;
    uint32_t pitch = 0;
    int prime_fd = -1;
    buffer_handle_t gralloc_handle = nullptr;
    std::unique_ptr<HwcLayer> hwc_layer;
  };

  static constexpr size_t kNumBuffers = 2;
  std::array<BootAnimBuffer, kNumBuffers> buffers_{};
  std::optional<GrallocBufferCache> gralloc_buffer_cache_;
  std::optional<size_t> front_buffer_idx_;
  bool anim_layer_created_ = false;
  AnimationHeader header_{};
  std::vector<uint32_t> frame_sizes_;
  std::vector<uint64_t> frame_offsets_;
  uint64_t frame_data_offset_ = 0;
  bool compressed_ = false;
  std::chrono::nanoseconds frame_duration_{0};
  uint32_t offset_x_ = 0;
  uint32_t offset_y_ = 0;
  std::string animation_path_;
  int first_frame_hold_ms_ = 0;
  UniqueFd fd_ = MakeUniqueFd(-1);
};

}  // namespace android::drm_hwcomposer
