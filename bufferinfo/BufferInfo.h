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

#include <cstdint>
#include <memory>
#include <string>

namespace android::drm_hwcomposer {

constexpr int kBufferMaxPlanes = 4;

enum class BufferFormat : int32_t {
  kUndefined,
  kXrgb8888,
  kRgba8888,
  kRgbaFp16,
  kRgba1010102,
  kR8,
};

enum class BufferColorEncoding : int32_t {
  kUndefined,
  kItuRec601,
  kItuRec709,
  kItuRec2020,
};

enum class BufferSampleRange : int32_t {
  kUndefined,
  kFullRange,
  kLimitedRange,
};

enum class BufferBlendMode : int32_t {
  kUndefined,
  kNone,
  kPreMult,
  kCoverage,
};

class PrimeFdsSharedBase {
 public:
  virtual ~PrimeFdsSharedBase() = default;
};

struct BufferInfo {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t format = 0; /* DRM_FORMAT_* from drm_fourcc.h */
  uint32_t pitches[kBufferMaxPlanes];
  uint32_t offsets[kBufferMaxPlanes];
  /* sizes[] is used only by mapper@4 metadata getter for internal purposes */
  uint32_t sizes[kBufferMaxPlanes];
  int prime_fds[kBufferMaxPlanes];
  uint64_t modifiers[kBufferMaxPlanes];

  std::string name;

  BufferColorEncoding color_encoding = BufferColorEncoding::kUndefined;
  BufferSampleRange sample_range = BufferSampleRange::kUndefined;
  BufferBlendMode blend_mode = BufferBlendMode::kUndefined;

  /* prime_fds field require valid file descriptors. While their lifecycle is
   * managed elsewhere. The shared_ptr is used to ensure that the fds are not
   * closed while the BufferInfo is still in use. */
  std::shared_ptr<PrimeFdsSharedBase> fds_shared;
};

}  // namespace android::drm_hwcomposer
