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

// NOLINTBEGIN(readability-magic-numbers)

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <aidl/android/hardware/graphics/common/Hdr.h>
#include <drm/drm_mode.h>
#include <xf86drmMode.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "backend/BackendDisplayCapabilities.h"
#include "drm/DrmMode.h"
#include "drm/DrmTestUtils.h"
#include "hwc/HwcDisplayConfigs.h"

namespace android::ui {
using aidl::android::hardware::graphics::common::Hdr;
}  // namespace android::ui

namespace android::drm_hwcomposer {

namespace {

DrmMode CreateModeFloat(uint16_t hdisplay, uint16_t vdisplay, float vrefresh,
                        uint32_t flags, uint32_t type, const char* name) {
  drmModeModeInfo mode_info{};
  // We use htotal = 2000, vtotal = 1000 to make math easy.
  mode_info.htotal = 2000;
  mode_info.vtotal = 1000;
  // clock = vrefresh * htotal * vtotal / 1000
  // clock = vrefresh * 2,000,000 / 1000 = vrefresh * 2000
  mode_info.clock = static_cast<uint32_t>(vrefresh * 2000.0F);

  mode_info.hdisplay = hdisplay;
  mode_info.vdisplay = vdisplay;
  mode_info.vrefresh = static_cast<uint32_t>(lround(vrefresh));
  mode_info.flags = flags;
  mode_info.type = type;
  strncpy(mode_info.name, name, DRM_DISPLAY_MODE_LEN - 1);
  return DrmMode(&mode_info);
}

class FakeBackendDisplayCapabilities : public BackendDisplayCapabilities {
 public:
  explicit FakeBackendDisplayCapabilities(std::vector<DrmMode> supported_modes)
      : supported_modes_(std::move(supported_modes)) {
  }

  std::vector<DrmMode> FilterModes(
      const std::vector<DrmMode>& modes) const override {
    std::vector<DrmMode> filtered;
    for (const auto& mode : modes) {
      EXPECT_EQ(mode.GetRawMode().flags & DRM_MODE_FLAG_3D_MASK, 0)
          << "Backend received a 3D mode: " << mode.GetName();
      for (const auto& supported : supported_modes_) {
        if (mode.GetRawMode().hdisplay == supported.GetRawMode().hdisplay &&
            mode.GetRawMode().vdisplay == supported.GetRawMode().vdisplay &&
            std::round(mode.GetVRefresh()) ==
                std::round(supported.GetVRefresh())) {
          filtered.push_back(mode);
          break;
        }
      }
    }
    return filtered;
  }

 private:
  std::vector<DrmMode> supported_modes_;
};

class MockBackendDisplayCapabilities : public BackendDisplayCapabilities {
 public:
  MOCK_METHOD(std::vector<DrmMode>, FilterModes, (const std::vector<DrmMode>&),
              (const, override));
  MOCK_METHOD(std::optional<std::vector<ui::Hdr>>, GetHdrTypesOverride, (),
              (const, override));
};

}  // namespace

class HwcDisplayConfigsGeneratorTest : public ::testing::Test {
 protected:
  FakeDrmDevice fake_device;
  HwcDisplayConfigsGenerator generator;
};

TEST_F(HwcDisplayConfigsGeneratorTest, GetDisplayConfigsBasicSuccess) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/false,
                                                      /*width=*/500,
                                                      /*height=*/300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
      CreateModeFloat(1280, 720, 60.0F, 0, 0, "720p60"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = false,
      .persistent_hdr_enabled = false,
  };

  const auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);

  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;

  EXPECT_EQ(configs.hwc_configs.size(), 2);
  EXPECT_NE(configs.preferred_config_id, 0);
  EXPECT_EQ(configs.mm_width, 500);
  EXPECT_EQ(configs.mm_height, 300);

  // Check preferred config
  auto preferred_config = configs.hwc_configs.find(configs.preferred_config_id);
  ASSERT_NE(preferred_config, configs.hwc_configs.end());
  EXPECT_EQ(preferred_config->second.mode.GetRawMode().hdisplay, 1920);
  EXPECT_EQ(preferred_config->second.mode.GetRawMode().vdisplay, 1080);
  EXPECT_EQ(preferred_config->second.output_type, OutputType::kSdr);
}

TEST_F(HwcDisplayConfigsGeneratorTest, GetDisplayConfigsHdrDisabledExternal) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/true, 500,
                                                      300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = true,
      .persistent_hdr_enabled = false,
  };

  const auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;
  EXPECT_EQ(configs.hwc_configs.size(), 1);
  EXPECT_EQ(configs.hwc_configs.begin()->second.output_type, OutputType::kSdr);
}

TEST_F(HwcDisplayConfigsGeneratorTest, GetDisplayConfigsHdrEnabledExternal) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/true, 500,
                                                      300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = true,
      .persistent_hdr_enabled = false,
      .external_hdr_enabled = true,
  };

  const auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;
  EXPECT_EQ(configs.hwc_configs.size(), 2);
  EXPECT_EQ(configs.hwc_configs.begin()->second.output_type,
            OutputType::kSystem);
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsHdrDisabledInternalViaBackendWithoutPersistent) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/false,
                                                      500, 300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
  };
  connector->SetModes(modes);

  MockBackendDisplayCapabilities capabilities;
  std::vector<ui::Hdr> hdr_types = {ui::Hdr::HDR10};
  EXPECT_CALL(capabilities, GetHdrTypesOverride())
      .WillOnce(testing::Return(hdr_types));
  EXPECT_CALL(capabilities, FilterModes(testing::_))
      .WillRepeatedly(testing::ReturnArg<0>());

  HwcConfigParameters params = {
      .use_color_pipeline = false,
      .persistent_hdr_enabled = false,
      .capabilities = &capabilities,
  };

  const auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;
  EXPECT_EQ(configs.hwc_configs.size(), 1);
  EXPECT_EQ(configs.hwc_configs.begin()->second.output_type, OutputType::kSdr);
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsHdrEnabledInternalViaBackendWithPersistent) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/false,
                                                      500, 300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
  };
  connector->SetModes(modes);

  MockBackendDisplayCapabilities capabilities;
  std::vector<ui::Hdr> hdr_types = {ui::Hdr::HDR10};
  EXPECT_CALL(capabilities, GetHdrTypesOverride())
      .WillOnce(testing::Return(hdr_types));
  EXPECT_CALL(capabilities, FilterModes(testing::_))
      .WillRepeatedly(testing::ReturnArg<0>());

  HwcConfigParameters params = {
      .use_color_pipeline = false,
      .persistent_hdr_enabled = true,
      .capabilities = &capabilities,
  };

  const auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;
  EXPECT_EQ(configs.hwc_configs.size(), 2);
  EXPECT_EQ(configs.hwc_configs.begin()->second.output_type,
            OutputType::kSystem);
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsHdrDisabledInternalWithoutPersistent) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/false,
                                                      500, 300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = true,
      .persistent_hdr_enabled = false,
  };

  const auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;
  EXPECT_EQ(configs.hwc_configs.size(), 1);
  EXPECT_EQ(configs.hwc_configs.begin()->second.output_type, OutputType::kSdr);
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsHdrEnabledInternalWithPersistent) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/false,
                                                      500, 300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = true,
      .persistent_hdr_enabled = true,
  };

  const auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;
  EXPECT_EQ(configs.hwc_configs.size(), 2);
  EXPECT_EQ(configs.hwc_configs.begin()->second.output_type,
            OutputType::kSystem);
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsHdrEnabledRegistersDoubleConfigs) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/true, 500,
                                                      300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
      CreateModeFloat(1280, 720, 60.0F, 0, 0, "720p60"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = true,
      .persistent_hdr_enabled = false,
      .external_hdr_enabled = true,
  };

  const auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;

  EXPECT_EQ(configs.hwc_configs.size(), 4);

  int hdr_count = 0;
  int sdr_count = 0;
  for (const auto& [_, config] : configs.hwc_configs) {
    switch (config.output_type) {
      case OutputType::kSystem:
        hdr_count++;
        break;
      case OutputType::kSdr:
        sdr_count++;
        break;
      default:
        FAIL();
    }
  }
  EXPECT_EQ(hdr_count, 2);
  EXPECT_EQ(sdr_count, 2);

  auto preferred_config = configs.hwc_configs.find(configs.preferred_config_id);
  ASSERT_NE(preferred_config, configs.hwc_configs.end());
  EXPECT_EQ(preferred_config->second.output_type, OutputType::kSystem);
  EXPECT_EQ(preferred_config->second.mode.GetRawMode().hdisplay, 1920);
}

TEST_F(HwcDisplayConfigsGeneratorTest, GetDisplayConfigsFilter3DModes) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1, false,
                                                      500, 300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
      CreateModeFloat(1920, 1080, 60.0F, DRM_MODE_FLAG_3D_FRAME_PACKING, 0,
                      "1080p60-3D"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {.use_color_pipeline = false,
                                .persistent_hdr_enabled = false};

  const auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;
  EXPECT_EQ(configs.hwc_configs.size(), 1);
  EXPECT_EQ(configs.hwc_configs.begin()->second.mode.GetRawMode().hdisplay,
            1920);
}

TEST_F(HwcDisplayConfigsGeneratorTest, GetDisplayConfigsFallbackPreferredMode) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1, false,
                                                      500, 300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 60.0F, DRM_MODE_FLAG_3D_FRAME_PACKING,
                      DRM_MODE_TYPE_PREFERRED, "1080p60-3D"),
      CreateModeFloat(1280, 720, 60.0F, 0, 0, "720p60"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {.use_color_pipeline = false,
                                .persistent_hdr_enabled = false};

  const auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;

  EXPECT_EQ(configs.hwc_configs.size(), 1);
  EXPECT_NE(configs.preferred_config_id, 0);

  auto preferred_config = configs.hwc_configs.find(configs.preferred_config_id);
  ASSERT_NE(preferred_config, configs.hwc_configs.end());
  EXPECT_EQ(preferred_config->second.mode.GetRawMode().hdisplay, 1280);
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       SanitizeGroupsEraseTooCloseRefreshRates) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1, false,
                                                      500, 300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
      CreateModeFloat(1920, 1080, 60.5F, 0, 0, "1080p60.5"),
      CreateModeFloat(1920, 1080, 90.0F, 0, 0, "1080p90"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {.use_color_pipeline = false,
                                .persistent_hdr_enabled = false};

  auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  auto& configs = *configs_opt;

  ASSERT_EQ(configs.hwc_configs.size(), 3);

  for (auto& [_, config] : configs.hwc_configs) {
    config.group_id = 1;
  }

  configs.SanitizeGroups();

  EXPECT_EQ(configs.hwc_configs.size(), 2);

  bool has_60 = false;
  bool has_60_5 = false;
  bool has_90 = false;
  for (const auto& [_, config] : configs.hwc_configs) {
    if (config.mode.GetVRefresh() == 60.0F)
      has_60 = true;
    if (config.mode.GetVRefresh() == 60.5F)
      has_60_5 = true;
    if (config.mode.GetVRefresh() == 90.0F)
      has_90 = true;
  }
  EXPECT_TRUE(has_60);
  EXPECT_FALSE(has_60_5);
  EXPECT_TRUE(has_90);
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       SanitizeGroupsPreserveDifferentOutputTypes) {
  HwcDisplayConfigs configs;

  configs.hwc_configs[1] = HwcDisplayConfig{
      .id = 1,
      .group_id = 1,
      .mode = CreateModeFloat(1920, 1080, 60.0F, 0, 0, "1080p60"),
      .output_type = OutputType::kSdr,
  };

  configs.hwc_configs[2] = HwcDisplayConfig{
      .id = 2,
      .group_id = 1,
      .mode = CreateModeFloat(1920, 1080, 60.0F, 0, 0, "1080p60"),
      .output_type = OutputType::kSystem,
  };

  configs.SanitizeGroups();

  EXPECT_EQ(configs.hwc_configs.size(), 2);
  ASSERT_TRUE(configs.hwc_configs.count(1));
  EXPECT_EQ(configs.hwc_configs.at(1).output_type, OutputType::kSdr);
  ASSERT_TRUE(configs.hwc_configs.count(2));
  EXPECT_EQ(configs.hwc_configs.at(2).output_type, OutputType::kSystem);
}

TEST_F(HwcDisplayConfigsGeneratorTest, GetDisplayConfigsNoIdRecycling) {
  HwcConfigParameters params = {.use_color_pipeline = false,
                                .persistent_hdr_enabled = false};

  auto connector1 = std::make_unique<FakeDrmConnector>(&fake_device, 1, false,
                                                       500, 300);
  std::vector<DrmMode> modes1 = {
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
  };
  connector1->SetModes(modes1);

  const auto configs_opt1 = generator.GenerateDisplayConfigs(*connector1,
                                                             params);
  ASSERT_TRUE(configs_opt1.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  ConfigId id1 = configs_opt1->hwc_configs.begin()->first;

  auto connector2 = std::make_unique<FakeDrmConnector>(&fake_device, 1, false,
                                                       500, 300);
  std::vector<DrmMode> modes2 = {
      CreateModeFloat(1280, 720, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "720p60"),
  };
  connector2->SetModes(modes2);

  const auto configs_opt2 = generator.GenerateDisplayConfigs(*connector2,
                                                             params);
  ASSERT_TRUE(configs_opt2.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  ConfigId id2 = configs_opt2->hwc_configs.begin()->first;

  EXPECT_NE(id1, id2);
  EXPECT_GT(id2, id1);
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsEmptyModesReturnsNullopt) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1, false,
                                                      500, 300);
  // Do not call SetModes() -> connector will have an empty modes list.

  HwcConfigParameters params = {.use_color_pipeline = false,
                                .persistent_hdr_enabled = false};

  auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  EXPECT_FALSE(configs_opt.has_value());
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsAllModesFilteredOutReturnsNullopt) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1, false,
                                                      500, 300);
  // All provided modes are 3D (unsupported)
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 60.0F, DRM_MODE_FLAG_3D_FRAME_PACKING, 0,
                      "1080p60-3D"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {.use_color_pipeline = false,
                                .persistent_hdr_enabled = false};

  auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  EXPECT_FALSE(configs_opt.has_value());
}

TEST_F(HwcDisplayConfigsGeneratorTest, GetDisplayConfigsPreferredModeNotFirst) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1, false,
                                                      500, 300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1280, 720, 60.0F, 0, 0, "720p60"),
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
      CreateModeFloat(1024, 768, 60.0F, 0, 0, "1024x768"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {.use_color_pipeline = false,
                                .persistent_hdr_enabled = false};

  const auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;

  auto preferred_config = configs.hwc_configs.find(configs.preferred_config_id);
  ASSERT_NE(preferred_config, configs.hwc_configs.end());
  EXPECT_EQ(preferred_config->second.mode.GetRawMode().hdisplay, 1920);
  EXPECT_EQ(preferred_config->second.mode.GetRawMode().vdisplay, 1080);
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsMultiplePreferredModesSelectsFirst) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1, false,
                                                      500, 300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
      CreateModeFloat(1280, 720, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "720p60"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {.use_color_pipeline = false,
                                .persistent_hdr_enabled = false};

  const auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;

  auto preferred_config = configs.hwc_configs.find(configs.preferred_config_id);
  ASSERT_NE(preferred_config, configs.hwc_configs.end());
  EXPECT_EQ(preferred_config->second.mode.GetRawMode().hdisplay, 1920);
  EXPECT_EQ(preferred_config->second.mode.GetRawMode().vdisplay, 1080);
}

TEST_F(HwcDisplayConfigsGeneratorTest, GetFakeModeVirtualDisplay) {
  auto configs = generator.GetFakeMode(1920, 1080);

  EXPECT_EQ(configs.hwc_configs.size(), 1);
  EXPECT_NE(configs.preferred_config_id, 0);

  auto config = configs.hwc_configs.find(configs.preferred_config_id);
  ASSERT_NE(config, configs.hwc_configs.end());
  EXPECT_EQ(config->second.mode.GetRawMode().hdisplay, 1920);
  EXPECT_EQ(config->second.mode.GetRawMode().vdisplay, 1080);
  EXPECT_EQ(config->second.mode.GetVRefresh(), 60.0F);
  EXPECT_EQ(config->second.output_type, OutputType::kSystem);
}

TEST_F(HwcDisplayConfigsGeneratorTest, GetFakeModeHeadlessZeroResolution) {
  // Ensure passing 0x0 during headless boot produces valid default structures
  // without division-by-zero or floating point anomalies.
  auto configs = generator.GetFakeMode(0, 0);

  EXPECT_EQ(configs.hwc_configs.size(), 1);
  EXPECT_NE(configs.preferred_config_id, 0);
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsHdrDisabledWithoutColorPipeline) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/true, 500,
                                                      300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = false,
      .persistent_hdr_enabled = true,
  };

  const auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;

  EXPECT_EQ(configs.hwc_configs.size(), 1);
  EXPECT_EQ(configs.hwc_configs.begin()->second.output_type, OutputType::kSdr);
}

TEST_F(HwcDisplayConfigsGeneratorTest, InitFilterModesViaCapabilities) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/false,
                                                      500, 300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 30.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p30"),
      CreateModeFloat(1920, 1080, 60.0F, 0, 0, "1080p60"),
      CreateModeFloat(1920, 1080, 90.0F, 0, 0, "1080p90"),
  };
  connector->SetModes(modes);

  // Fake capabilities that only support 60Hz
  std::vector<DrmMode> supported_modes = {
      CreateModeFloat(1920, 1080, 60.0F, 0, 0, "1080p60"),
  };
  FakeBackendDisplayCapabilities capabilities(supported_modes);

  HwcConfigParameters params = {
      .use_color_pipeline = false,
      .persistent_hdr_enabled = false,
      .capabilities = &capabilities,
  };

  const auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;

  // Only 60Hz should remain
  EXPECT_EQ(configs.hwc_configs.size(), 1);
  EXPECT_EQ(configs.hwc_configs.begin()->second.mode.GetVRefresh(), 60.0F);
}

TEST_F(HwcDisplayConfigsGeneratorTest, Init3DModesFilteredBeforeBackend) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/false,
                                                      500, 300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
      CreateModeFloat(1920, 1080, 60.0F, DRM_MODE_FLAG_3D_FRAME_PACKING, 0,
                      "1080p60-3D"),
  };
  connector->SetModes(modes);

  MockBackendDisplayCapabilities mock_capabilities;

  // Verify that the backend's FilterModes is called with a list of modes
  // that does NOT contain the 3D mode.
  EXPECT_CALL(mock_capabilities, FilterModes(::testing::_))
      .WillOnce([](const std::vector<DrmMode>& filtered_modes) {
        EXPECT_EQ(filtered_modes.size(), 1);
        EXPECT_EQ(filtered_modes[0].GetRawMode().flags & DRM_MODE_FLAG_3D_MASK,
                  0);
        return filtered_modes;
      });

  HwcConfigParameters params = {
      .use_color_pipeline = false,
      .persistent_hdr_enabled = false,
      .capabilities = &mock_capabilities,
  };

  auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsMaxRefreshRatePruningInternal) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/false,
                                                      500, 300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 30.0F, 0, 0, "1080p30"),
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
      CreateModeFloat(1920, 1080, 90.0F, 0, 0, "1080p90"),
      CreateModeFloat(1920, 1080, 120.0F, 0, 0, "1080p120"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = false,
      .persistent_hdr_enabled = false,
      .max_refresh_rate = 60.0F,
  };

  auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;

  EXPECT_EQ(configs.hwc_configs.size(), 2);
  for (const auto& [_, config] : configs.hwc_configs) {
    EXPECT_LE(config.mode.GetVRefresh(), 61.0F);
  }
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsMaxRefreshRateIgnoredExternal) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/true, 500,
                                                      300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 30.0F, 0, 0, "1080p30"),
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
      CreateModeFloat(1920, 1080, 90.0F, 0, 0, "1080p90"),
      CreateModeFloat(1920, 1080, 120.0F, 0, 0, "1080p120"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = false,
      .persistent_hdr_enabled = false,
      .max_refresh_rate = 60.0F,
  };

  auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  EXPECT_EQ(configs_opt->hwc_configs.size(), 4);
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsFallbackPreferredModeWhenPrunedByMaxRefreshRate) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/false,
                                                      500, 300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 120.0F, 0, DRM_MODE_TYPE_PREFERRED,
                      "1080p120"),
      CreateModeFloat(1920, 1080, 60.0F, 0, 0, "1080p60"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = false,
      .persistent_hdr_enabled = false,
      .max_refresh_rate = 60.0F,
  };

  auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;

  EXPECT_EQ(configs.hwc_configs.size(), 1);
  EXPECT_NE(configs.preferred_config_id, 0);

  auto preferred_config = configs.hwc_configs.find(configs.preferred_config_id);
  ASSERT_NE(preferred_config, configs.hwc_configs.end());
  EXPECT_EQ(preferred_config->second.mode.GetVRefresh(), 60.0F);
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsMinRefreshRatePruningInternal) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/false,
                                                      500, 300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 30.0F, 0, 0, "1080p30"),
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
      CreateModeFloat(1920, 1080, 90.0F, 0, 0, "1080p90"),
      CreateModeFloat(1920, 1080, 120.0F, 0, 0, "1080p120"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = false,
      .persistent_hdr_enabled = false,
      .min_refresh_rate = 60.0F,
  };

  auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;

  EXPECT_EQ(configs.hwc_configs.size(), 3);
  for (const auto& [_, config] : configs.hwc_configs) {
    EXPECT_GE(config.mode.GetVRefresh(), 59.0F);
  }
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsMinRefreshRateIgnoredExternal) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/true, 500,
                                                      300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 30.0F, 0, 0, "1080p30"),
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
      CreateModeFloat(1920, 1080, 90.0F, 0, 0, "1080p90"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = false,
      .persistent_hdr_enabled = false,
      .min_refresh_rate = 60.0F,
  };

  auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  EXPECT_EQ(configs_opt->hwc_configs.size(), 3);
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsMinAndMaxRefreshRateCombined) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/false,
                                                      500, 300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 30.0F, 0, 0, "1080p30"),
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
      CreateModeFloat(1920, 1080, 90.0F, 0, 0, "1080p90"),
      CreateModeFloat(1920, 1080, 120.0F, 0, 0, "1080p120"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = false,
      .persistent_hdr_enabled = false,
      .min_refresh_rate = 60.0F,
      .max_refresh_rate = 90.0F,
  };

  auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;

  EXPECT_EQ(configs.hwc_configs.size(), 2);
  for (const auto& [_, config] : configs.hwc_configs) {
    EXPECT_GE(config.mode.GetVRefresh(), 59.0F);
    EXPECT_LE(config.mode.GetVRefresh(), 91.0F);
  }
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsForceDisableMrrInternal) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/false,
                                                      500, 300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 60.0F, 0, 0, "1080p60"),
      CreateModeFloat(1920, 1080, 90.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p90"),
      CreateModeFloat(1920, 1080, 120.0F, 0, 0, "1080p120"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = false,
      .persistent_hdr_enabled = false,
      .force_disable_mrr = true,
  };

  auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const auto& configs = *configs_opt;

  EXPECT_EQ(configs.hwc_configs.size(), 1);
  EXPECT_EQ(configs.hwc_configs.begin()->second.mode.GetVRefresh(), 90.0F);
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsForceDisableMrrIgnoredExternal) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/true, 500,
                                                      300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 60.0F, 0, 0, "1080p60"),
      CreateModeFloat(1920, 1080, 90.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p90"),
      CreateModeFloat(1920, 1080, 120.0F, 0, 0, "1080p120"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = false,
      .persistent_hdr_enabled = false,
      .force_disable_mrr = true,
  };

  auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  EXPECT_EQ(configs_opt->hwc_configs.size(), 3);
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       GetDisplayConfigsAllModesPrunedReturnsNullopt) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/false,
                                                      500, 300);
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 30.0F, 0, 0, "1080p30"),
      CreateModeFloat(1920, 1080, 60.0F, 0, DRM_MODE_TYPE_PREFERRED, "1080p60"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = false,
      .persistent_hdr_enabled = false,
      .min_refresh_rate = 90.0F,
  };

  auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  EXPECT_FALSE(configs_opt.has_value());
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       SanitizeGroupsPreservesPreferredConfigWhenLowerIdModeIsWithinOneHz) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/false,
                                                      500, 300);
  // Mode 0 is 59.94Hz (non-preferred), Mode 1 is 60.00Hz (preferred).
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 59.94F, 0, 0, "1080p59_94"),
      CreateModeFloat(1920, 1080, 60.00F, 0, DRM_MODE_TYPE_PREFERRED,
                      "1080p60"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = false,
      .persistent_hdr_enabled = false,
  };

  auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  if (!configs_opt) {
    return;
  }
  auto configs = *configs_opt;
  ASSERT_EQ(configs.hwc_configs.size(), 2U);

  // Place both configs into the same seamless config group (group_id = 1),
  // matching HwcDisplay::SetConfigGroupsForActiveConfig() on an internal panel.
  for (auto& [id, cfg] : configs.hwc_configs) {
    cfg.group_id = 1;
  }

  const ConfigId initial_preferred_id = configs.preferred_config_id;
  configs.SanitizeGroups();

  EXPECT_EQ(configs.hwc_configs.size(), 1U);
  EXPECT_EQ(configs.preferred_config_id, initial_preferred_id);
  const auto it = configs.hwc_configs.find(configs.preferred_config_id);
  ASSERT_NE(it, configs.hwc_configs.end())
      << "SanitizeGroups() erased preferred_config_id ("
      << configs.preferred_config_id
      << ") without remapping when a lower-ID mode was within 1Hz";
  EXPECT_STREQ(it->second.mode.GetRawMode().name, "1080p60");
}

TEST_F(HwcDisplayConfigsGeneratorTest,
       SanitizeGroupsPreservesPreferredConfigAcrossTransitiveNearOneHzChain) {
  auto connector = std::make_unique<FakeDrmConnector>(&fake_device, 1,
                                                      /*is_external=*/false,
                                                      500, 300);
  // Mode 0 is 59.40Hz, Mode 1 is 59.94Hz, Mode 2 is 60.00Hz (preferred).
  // Even though Mode 0 and Mode 1 are within 1Hz of each other and Mode 1 and
  // Mode 2 are within 1Hz of each other, SanitizeGroups() must eliminate the
  // non-preferred neighbors of the preferred config first so the 60.00Hz
  // preferred mode is always preserved.
  std::vector<DrmMode> modes = {
      CreateModeFloat(1920, 1080, 59.40F, 0, 0, "1080p59_40"),
      CreateModeFloat(1920, 1080, 59.94F, 0, 0, "1080p59_94"),
      CreateModeFloat(1920, 1080, 60.00F, 0, DRM_MODE_TYPE_PREFERRED,
                      "1080p60"),
  };
  connector->SetModes(modes);

  HwcConfigParameters params = {
      .use_color_pipeline = false,
      .persistent_hdr_enabled = false,
  };

  auto configs_opt = generator.GenerateDisplayConfigs(*connector, params);
  ASSERT_TRUE(configs_opt.has_value());
  if (!configs_opt) {
    return;
  }
  auto configs = *configs_opt;
  ASSERT_EQ(configs.hwc_configs.size(), 3U);
  for (auto& [id, cfg] : configs.hwc_configs) {
    cfg.group_id = 1;
  }

  const ConfigId initial_preferred_id = configs.preferred_config_id;
  configs.SanitizeGroups();

  EXPECT_EQ(configs.preferred_config_id, initial_preferred_id);
  const auto it = configs.hwc_configs.find(configs.preferred_config_id);
  ASSERT_NE(it, configs.hwc_configs.end());
  EXPECT_STREQ(it->second.mode.GetRawMode().name, "1080p60");
}

TEST(HwcDisplayConfigTest, IsSimilar) {
  const HwcDisplayConfig base{
      .id = 1,
      .group_id = 1,
      .mode = CreateModeFloat(1920, 1080, 60.0F, 0, 0, "1080p60"),
      .output_type = OutputType::kSdr,
  };

  // Identical mode and output_type with different id/group_id.
  HwcDisplayConfig similar = base;
  similar.id = 42;
  similar.group_id = 7;
  EXPECT_TRUE(base.IsSimilar(similar));

  // Refresh rate within 1.0 Hz epsilon (e.g. 59.94 Hz vs 60.0 Hz).
  HwcDisplayConfig close_refresh = base;
  close_refresh.mode = CreateModeFloat(1920, 1080, 59.94F, 0, 0, "1080p59_94");
  EXPECT_TRUE(base.IsSimilar(close_refresh));

  // Refresh rate differing by more than 1.0 Hz.
  HwcDisplayConfig diff_refresh = base;
  diff_refresh.mode = CreateModeFloat(1920, 1080, 58.9F, 0, 0, "1080p58_9");
  EXPECT_FALSE(base.IsSimilar(diff_refresh));

  // Different resolution.
  HwcDisplayConfig diff_width = base;
  diff_width.mode = CreateModeFloat(2560, 1080, 60.0F, 0, 0, "2560x1080p60");
  EXPECT_FALSE(base.IsSimilar(diff_width));

  HwcDisplayConfig diff_height = base;
  diff_height.mode = CreateModeFloat(1920, 1200, 60.0F, 0, 0, "1920x1200p60");
  EXPECT_FALSE(base.IsSimilar(diff_height));

  // Different output_type.
  HwcDisplayConfig diff_output = base;
  diff_output.output_type = OutputType::kHdr10;
  EXPECT_FALSE(base.IsSimilar(diff_output));
}

}  // namespace android::drm_hwcomposer

// NOLINTEND(readability-magic-numbers)
